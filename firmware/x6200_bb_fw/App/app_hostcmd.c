#include "app_hostcmd.h"

#include <string.h>

#include "app_nvram.h"
#include "app_power.h"
#include "app_scheduler.h"
#include "app_stream.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "bsp_uart.h"
#include "drv_nvram.h"

#define LOG_TAG "app.hostcmd"

/* Host calibration RAM shadow windows (see app_hostcmd.h). */
#define HOSTCMD_CALIB_READ_BASE  0x0100u
#define HOSTCMD_CALIB_WRITE_BASE 0xF000u

/* USART2 receive is shared by framing: App_Stream owns it in custom framing,
 * default framing has no commanding consumer and is drained so the ring cannot
 * back up. */
static void hostcmd_drain(void) {
    uint8_t c;

    if (App_Stream_GetMode() == APP_STREAM_MODE_CUSTOM) {
        return;
    }
    while (Bsp_Uart_ReadChar(BSP_UART_AUX, &c) == 1) {
    }
}

int App_HostCmd_Init(void) {
    /* USART2 is armed for receive by App_Stream_Init. */
    return App_Scheduler_Add(hostcmd_drain, 10u);
}

int App_HostCmd_CalibSave(void) {
    if (App_Power_IsShuttingDown()) {
        LOG_WARN("calib save refused while shutting down");
        return -1;
    }
    /* Host writes update the shadow from the I2C ISR; snapshot it under the
     * same lock so the EEPROM image is a coherent block. */
    DrvNvramCalib snap;

    uint32_t basepri = Bsp_Irq_SaveAudio();
    snap = *App_Nvram_Calib();
    Bsp_Irq_RestoreAudio(basepri);

    const int rc = Drv_Nvram_CalibSave(&snap);
    if (rc != 0) {
        LOG_ERROR("calib save failed (%d)", rc);
    }
    return rc;
}

int App_HostCmd_CalibDump(void) {
    /* Host command 0x8003: report the calibration block. The block is a
     * fixed-size EEPROM image; log its size and the marker/version bytes so the
     * host log shows the dump ran. */
    const DrvNvramCalib *calib = App_Nvram_Calib();
    const uint8_t       *raw   = (const uint8_t *)calib;

    LOG_INFO("calib dump: %u B, marker 0x%02x, version 0x%02x",
             (unsigned)sizeof(*calib), (unsigned)raw[DRV_NVRAM_CALIB_MARK_OFFSET],
             (unsigned)raw[DRV_NVRAM_CALIB_VER_OFFSET]);
    return 0;
}

int App_HostCmd_CalibWindowRead(uint16_t addr, uint8_t *dst, size_t len) {
    /* Read shadow window 0x0100..0x02FA: absolute addr -> intra-region offset. */
    if (dst == 0 || len == 0u) {
        return -1;
    }
    if (addr < HOSTCMD_CALIB_READ_BASE) {
        return -1;
    }

    size_t off = (size_t)(addr - HOSTCMD_CALIB_READ_BASE);
    if (off + len > DRV_NVRAM_CALIB_LEN) {
        return -1;
    }

    const DrvNvramCalib *calib = App_Nvram_Calib();
    memcpy(dst, (const uint8_t *)calib + off, len);
    return 0;
}

int App_HostCmd_CalibWindowWrite(uint16_t addr, const uint8_t *src, size_t len) {
    /* Write shadow window 0xF000..0xF1FA: absolute addr -> intra-region offset. */
    if (src == 0 || len == 0u) {
        return -1;
    }
    if (addr < HOSTCMD_CALIB_WRITE_BASE) {
        return -1;
    }

    size_t off = (size_t)(addr - HOSTCMD_CALIB_WRITE_BASE);
    if (off + len > DRV_NVRAM_CALIB_LEN) {
        return -1;
    }

    return App_Nvram_CalibWrite((uint16_t)off, src, len);
}
