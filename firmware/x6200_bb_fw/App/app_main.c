#include "app_main.h"

#include <errno.h>

#include "app_alc.h"
#include "app_alc_probe.h"
#include "app_event.h"
#include "app_fpga.h"
#include "app_hostcmd.h"
#include "app_hostlink.h"
#include "app_hostlink_ext.h"
#include "app_housekeeping.h"
#include "app_nvram.h"
#include "app_pa_temp_comp.h"
#include "app_periph.h"
#include "app_power.h"
#include "app_protect.h"
#include "app_ptt.h"
#include "app_atu.h"
#include "app_radio.h"
#include "app_radio_rfpath.h"
#include "app_radio_state.h"
#include "app_scheduler.h"
#include "app_stream.h"
#include "app_telemetry.h"
#include "app_tx_monitor.h"
#include "app_tx_latch.h"
#include "bsp_board.h"
#include "bsp_boot.h"
#include "bsp_init.h"
#include "bsp_log.h"
#include "bsp_time.h"
#include "sdr_spectrum.h"

#include "bsp_gpio.h"
#include "drv_clockgen.h"
#include "drv_hm_key.h"
#include "drv_pa_bias.h"
#include "main.h"

#if APP_CONSOLE_ENABLE
#include "app_cal.h"
#include "app_console.h"
#include "app_prof.h"
#endif

#define LOG_TAG "app.main"


static void app_init(void) {
    int rc;
    int clockgen_rc;

    App_TxLatch_Init();
    Bsp_Init();
    Bsp_Log_Init();
    Bsp_Boot_LogResetCause();
    LOG_INFO("x6200_bb_fw boot " BOARD_FW_VERSION);
    /* Lit from boot until the host brings the radio up: a steady green marks the
     * firmware as alive while it initializes. */
    Bsp_Board_SetStatusLedGreen(true);
    App_Power_Init();
    /* Let the PMIC rails settle before the clock generator is probed. */
    Bsp_Time_DelayMs(100u);
    /* 5P49V6965 clock generator: OUT1 = 122.88 MHz to the FPGA. Runs after the
     * PMIC rails and before the FPGA/NVRAM/DSP consumers. */
    clockgen_rc = Drv_ClockGen_Init();
    if (clockgen_rc == 0) {
        LOG_INFO("clock gen ok");
    } else if (clockgen_rc == -ENODEV) {
        LOG_WARN("clock gen not found (%d), continuing", clockgen_rc);
    } else {
        LOG_WARN("clock gen init failed (%d), continuing", clockgen_rc);
    }
    App_Nvram_Init();
    App_TxLatch_Report(APP_TX_LATCH_FAULT_CALIB, App_Nvram_CalibValid());
    /* Latch the persisted charger-enable preference before the protection tick
     * starts; a stored 0 keeps the charger inhibited from the first burst. */
    App_Protect_SetChargeEnabled(App_Nvram_ChargeEnabled());
    /* Let the 122.88 MHz output settle before the FPGA is brought up. */
    Bsp_Time_DelayMs(40u);
    rc = App_Fpga_Init(App_Nvram_FpgaCalib());
    /* The FPGA answers only when its 122.88 MHz clock is present, so a failed
     * probe is the one available confirmation that the 5P49V6965 is running:
     * re-program the clock once and retry the FPGA before giving up. */
    if (rc != 0 && clockgen_rc == 0) {
        LOG_WARN("fpga not found (%d), re-running clock gen", rc);
        if (Drv_ClockGen_Init() == 0) {
            Bsp_Time_DelayMs(40u);
            rc = App_Fpga_Init(App_Nvram_FpgaCalib());
        }
        if (rc != 0) {
            LOG_ERROR("fpga still not found (%d) after clock gen retry", rc);
        }
    }
    App_TxLatch_Report(APP_TX_LATCH_FAULT_FPGA, rc == 0);
    Sdr_Spectrum_Init();
    App_Alc_Init();
    /* Event queues must exist before the radio can publish mode transitions. */
    if (App_Event_Init() != 0) {
        LOG_ERROR("event init failed, continuing without dispatcher");
    }
    /* PTT arbiter before the radio: the CW keyer (started with the codec) pushes
     * its TX request into it. */
    if (App_Ptt_Init() != 0) {
        LOG_ERROR("ptt init failed, continuing without ptt arbiter");
    }
    App_Radio_Init();
    App_RadioState_Init();
    App_TxMonitor_Init();
    (void)App_Periph_Init();
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PCA9535, App_Periph_PcaOk());
    App_TxLatch_Report(APP_TX_LATCH_FAULT_ADC, App_Periph_AdcOk());
    rc = Drv_PaBias_Init(App_Periph_HwRev(), App_Nvram_Calib()->bias_drive,
                         App_Nvram_Calib()->bias_final);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS, rc == 0);
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PA_BIAS_REV,
                       rc != 0 || Drv_PaBias_IsEnabled());
    if (App_PaTempComp_Init() != 0) {
        LOG_ERROR("pa temp comp init failed, continuing without compensation");
    }
    App_RadioRfPath_Init();
    App_Atu_Init();
    rc = App_Protect_Init();
    App_TxLatch_Report(APP_TX_LATCH_FAULT_PROTECT, rc == 0);
    App_TxLatch_Seal();
    if (App_TxLatch_IsBlocked()) {
        LOG_WARN("tx blocked: boot latch faults 0x%02X",
                 (unsigned)App_TxLatch_GetFaults());
    }
    /* Extended host page before the transport: the write hook routes into it. */
    App_HostLinkExt_Init();
    App_HostLink_Init();
    if (Drv_HmKey_Init() != 0) {
        LOG_ERROR("hand-mic key init failed, continuing without hkey");
    }
    App_Telemetry_Init();
    /* Owns the USART2 receive arming and the custom framing; must run before the
     * task that drains the same port in the default framing. */
    App_Stream_Init();
    App_HostCmd_Init();
#if APP_CONSOLE_ENABLE
    rc = App_CalBias_Init();
    if (rc == 0) {
        rc = App_CalAlc_Init();
    }
    if (rc == 0) {
        rc = App_CalTandem_Init();
    }
#if APP_IMD_ENABLE
    if (rc == 0) {
        rc = App_CalImd_Init();
    }
#endif
    App_Prof_Init();
    App_Console_Init();
#endif
    App_Housekeeping_Init();
    App_AlcProbe_Init();
}

void App_Main(void) {
    app_init();
    App_Scheduler_Run();
}
