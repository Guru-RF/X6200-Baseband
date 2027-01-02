#include "drv_adc_mon.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "adc.h"
#include "bsp_irq.h"
#include "bsp_prof.h"
#include "bsp_time.h"

/*
 * Continuous conversion keeps ADSTART set and the DMA circular, so a scan is
 * completed every ~156 us without software triggers. The DMA ISR copies the
 * finished scan out of the circular buffer because the next scan starts
 * overwriting it immediately. The NTC conversion goes raw -> node voltage
 * (Vref = 3.3 V) -> Rntc = Rpu*V/(Vpu - V) from the +5 V pull-up divider, then
 * 1/T = 1/T0 + ln(R/R25)/B.
 */

#define DRV_ADC_MON_RAW_FULL_SCALE 4096u
#define DRV_ADC_MON_NTC_T0_K       298.15f
#define DRV_ADC_MON_KELVIN_TO_C    273.15f

/* Scan age that still counts as fresh: tolerates ISR delay and critical
 * sections without hiding stale readings. */
#define DRV_ADC_MON_FRESH_MS 5u
/* Consecutive equal NDTR observations across housekeeping calls that indicate
 * a stopped stream rather than a circular-buffer phase coincidence. */
#define DRV_ADC_MON_PROBE_STALL_TICKS 3u

typedef struct {
    volatile bool     scan_valid;
    volatile bool     fault;
    volatile bool     restart_req;
    volatile uint8_t  discard;
    volatile uint32_t restart_count;
    volatile uint32_t last_scan_cycles;
    uint32_t          fresh_cycles;
    uint32_t          probe_ndtr;
    uint8_t           probe_stall;
} DrvAdcMonState;

static uint16_t s_raw[2u * DRV_ADC_MON_CH_COUNT]
    __attribute__((section(".dma_d2"), aligned(32)));
static volatile uint16_t s_scan[DRV_ADC_MON_CH_COUNT];

static volatile uint32_t     s_scan_count;
static volatile uint32_t     s_overrun_count;
static volatile uint32_t     s_dma_error_count;
static volatile uint32_t     s_max_gap_cycles;
static bool                  s_have_last_scan;
static DrvAdcMonScanCallback s_scan_callback;
static DrvAdcMonState        s_mon;

static int adc_mon_start_dma(void) {
    if (HAL_ADC_Start_DMA(&hadc1, (uint32_t *)s_raw,
                          2u * DRV_ADC_MON_CH_COUNT) != HAL_OK) {
        return -1;
    }
    /* The ADC IRQ is disabled in CubeMX, so an enabled overrun interrupt would
     * leave a permanently pending NVIC request. The scan ISR polls OVR. */
    __HAL_ADC_DISABLE_IT(&hadc1, ADC_IT_OVR);
    return 0;
}

int Drv_AdcMon_Init(void) {
    uint32_t t0;

    s_mon.scan_valid = false;
    s_mon.fault = false;
    s_mon.restart_req = false;
    s_mon.discard = 0u;
    s_mon.restart_count = 0u;
    s_mon.last_scan_cycles = 0u;
    s_mon.fresh_cycles = (uint32_t)(((uint64_t)Bsp_Time_GetCpuHz() *
                                     DRV_ADC_MON_FRESH_MS) / 1000u);
    s_mon.probe_ndtr = 0u;
    s_mon.probe_stall = 0u;
    s_scan_count = 0u;
    s_overrun_count = 0u;
    s_dma_error_count = 0u;
    s_max_gap_cycles = 0u;
    s_have_last_scan = false;

    if (HAL_ADCEx_Calibration_Start(&hadc1, LL_ADC_CALIB_OFFSET_LINEARITY,
                                    ADC_SINGLE_ENDED) != HAL_OK) {
        s_mon.fault = true;
        s_mon.restart_req = true;
        return -1;
    }
    if (adc_mon_start_dma() != 0) {
        s_mon.fault = true;
        s_mon.restart_req = true;
        return -1;
    }
    /* Continuous mode starts converting immediately; wait for the first scan
     * so the read API never returns an uninitialised copy. */
    t0 = Bsp_Time_GetMs();
    while (!s_mon.scan_valid) {
        if ((Bsp_Time_GetMs() - t0) > 10u) {
            s_mon.fault = true;
            s_mon.restart_req = true;
            return -1;
        }
    }
    return 0;
}

int Drv_AdcMon_Sample(void) {
    uint32_t last;
    uint32_t now;

    if (!s_mon.scan_valid || s_mon.fault || s_mon.restart_req) {
        return -1;
    }
    /* Read the timestamp before the current cycles so preemption between the
     * two reads cannot produce a negative age. */
    last = s_mon.last_scan_cycles;
    now = Bsp_Time_GetCycles();
    if ((uint32_t)(now - last) > s_mon.fresh_cycles) {
        return -1;
    }
    return 0;
}

bool Drv_AdcMon_HasFault(void) {
    return s_mon.fault;
}

static int adc_mon_restart(void) {
    DMA_HandleTypeDef *dma = hadc1.DMA_Handle;
    DMA_Stream_TypeDef *stream = (DMA_Stream_TypeDef *)dma->Instance;

    HAL_NVIC_DisableIRQ(DMA1_Stream7_IRQn);
    HAL_NVIC_ClearPendingIRQ(DMA1_Stream7_IRQn);
    if (HAL_ADC_Stop_DMA(&hadc1) != HAL_OK) {
        HAL_NVIC_EnableIRQ(DMA1_Stream7_IRQn);
        return -1;
    }
    __HAL_ADC_CLEAR_FLAG(&hadc1, ADC_FLAG_EOC | ADC_FLAG_EOS | ADC_FLAG_OVR);
    __HAL_DMA_CLEAR_FLAG(dma, DMA_FLAG_TCIF3_7 | DMA_FLAG_HTIF3_7 |
                              DMA_FLAG_TEIF3_7 | DMA_FLAG_DMEIF3_7 |
                              DMA_FLAG_FEIF3_7);
    /* HAL keeps the error state bits latched and would route the following
     * completion interrupts back into the error callback. */
    CLEAR_BIT(hadc1.State,
              HAL_ADC_STATE_ERROR_INTERNAL | HAL_ADC_STATE_ERROR_DMA);
    hadc1.ErrorCode = HAL_ADC_ERROR_NONE;
    if (dma->State != HAL_DMA_STATE_READY) {
        dma->State = HAL_DMA_STATE_READY;
    }
    if (adc_mon_start_dma() != 0) {
        HAL_NVIC_EnableIRQ(DMA1_Stream7_IRQn);
        return -1;
    }
    s_mon.discard = 1u;
    s_mon.scan_valid = false;
    s_have_last_scan = false;
    s_mon.restart_count++;
    s_mon.restart_req = false;
    s_mon.fault = true;
    s_mon.probe_ndtr = stream->NDTR;
    s_mon.probe_stall = 0u;
    HAL_NVIC_EnableIRQ(DMA1_Stream7_IRQn);
    return 0;
}

static void adc_mon_probe_dma(void) {
    DMA_Stream_TypeDef *stream =
        (DMA_Stream_TypeDef *)hadc1.DMA_Handle->Instance;
    uint32_t ndtr;

    if ((stream->CR & DMA_SxCR_EN) == 0u) {
        s_mon.fault = true;
        s_mon.restart_req = true;
        return;
    }
    /* NDTR is updated by hardware regardless of CPU delays, so consecutive
     * equal readings cannot be explained by ISR or scheduler latency. */
    ndtr = stream->NDTR;
    if (ndtr != s_mon.probe_ndtr) {
        s_mon.probe_ndtr = ndtr;
        s_mon.probe_stall = 0u;
        return;
    }
    if (s_mon.probe_stall < UINT8_MAX) {
        s_mon.probe_stall++;
    }
    if (s_mon.probe_stall >= DRV_ADC_MON_PROBE_STALL_TICKS) {
        s_mon.fault = true;
        s_mon.restart_req = true;
    }
}

void Drv_AdcMon_Service(void) {
    if (!s_mon.restart_req &&
        __HAL_ADC_GET_FLAG(&hadc1, ADC_FLAG_OVR)) {
        s_overrun_count++;
        s_mon.fault = true;
        s_mon.restart_req = true;
    }
    if (!s_mon.restart_req) {
        adc_mon_probe_dma();
    }
    if (s_mon.restart_req) {
        (void)adc_mon_restart();
    }
}

/* Runs in the DMA1 Stream7 ISR for one of the two scan halves. */
static void adc_mon_scan_ready(ADC_HandleTypeDef *hadc, size_t offset) {
    uint32_t now;
    size_t   i;

    if (__HAL_ADC_GET_FLAG(hadc, ADC_FLAG_OVR)) {
        if (!s_mon.restart_req) {
            s_overrun_count++;
        }
        s_mon.fault = true;
        s_mon.restart_req = true;
        return;
    }
    if (s_mon.discard > 0u) {
        s_mon.discard--;
        return;
    }

    for (i = 0; i < DRV_ADC_MON_CH_COUNT; i++) {
        s_scan[i] = s_raw[offset + i];
    }

    now = Bsp_Time_GetCycles();
    if (s_have_last_scan) {
        uint32_t gap = now - s_mon.last_scan_cycles;
        if (gap > s_max_gap_cycles) {
            s_max_gap_cycles = gap;
        }
    } else {
        s_have_last_scan = true;
    }
    s_mon.last_scan_cycles = now;
    s_scan_count++;
    __HAL_ADC_CLEAR_FLAG(hadc, ADC_FLAG_EOC | ADC_FLAG_EOS | ADC_FLAG_OVR);
    s_mon.scan_valid = true;
    if (!s_mon.restart_req) {
        s_mon.fault = false;
    }

    if (s_scan_callback != 0) {
        s_scan_callback(s_scan, DRV_ADC_MON_CH_COUNT);
    }
}

void HAL_ADC_ConvHalfCpltCallback(ADC_HandleTypeDef *hadc) {
    if (hadc->Instance != ADC1) {
        return;
    }
    BSP_PROF_ISR_BEGIN(BSP_PROF_ISR_ADC_MON, prof_start);
    adc_mon_scan_ready(hadc, 0u);
    BSP_PROF_ISR_END(BSP_PROF_ISR_ADC_MON, prof_start);
}

void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *hadc) {
    if (hadc->Instance != ADC1) {
        return;
    }
    BSP_PROF_ISR_BEGIN(BSP_PROF_ISR_ADC_MON, prof_start);
    adc_mon_scan_ready(hadc, DRV_ADC_MON_CH_COUNT);
    BSP_PROF_ISR_END(BSP_PROF_ISR_ADC_MON, prof_start);
}

void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *hadc) {
    if (hadc->Instance == ADC1) {
        s_dma_error_count++;
        s_mon.fault = true;
        s_mon.restart_req = true;
    }
}

int Drv_AdcMon_SetScanCallback(DrvAdcMonScanCallback cb) {
    uint32_t irq = Bsp_Irq_SaveLow();

    s_scan_callback = cb;
    Bsp_Irq_RestoreLow(irq);
    return 0;
}

void Drv_AdcMon_TakeStats(DrvAdcMonStats *out) {
    uint32_t irq;

    if (out == 0) {
        return;
    }
    irq = Bsp_Irq_SaveLow();
    out->scans = s_scan_count;
    out->overruns = s_overrun_count;
    out->dma_errors = s_dma_error_count;
    out->restarts = s_mon.restart_count;
    out->max_gap_cycles = s_max_gap_cycles;
    s_max_gap_cycles = 0u;
    Bsp_Irq_RestoreLow(irq);
}

static bool adc_mon_scan_usable(void) {
    return s_mon.scan_valid && !s_mon.fault && !s_mon.restart_req;
}

int Drv_AdcMon_ReadRaw(DrvAdcMonChannel ch, uint16_t *raw) {
    if (raw == 0 || (unsigned)ch >= (unsigned)DRV_ADC_MON_CH_COUNT ||
        !adc_mon_scan_usable()) {
        return -1;
    }
    *raw = s_scan[ch];
    return 0;
}

int Drv_AdcMon_ReadVextMv(uint16_t *mv) {
    if (mv == 0 || !adc_mon_scan_usable()) {
        return -1;
    }
    *mv = (uint16_t)(((uint32_t)s_scan[DRV_ADC_MON_VEXT] *
                      DRV_ADC_MON_VEXT_FULL_SCALE_MV) >>
                     12);
    return 0;
}

int Drv_AdcMon_PaRawFromTempMc(int32_t temp_mc, uint16_t *raw) {
    float t_k;
    float r_ntc;
    float v_node_mv;
    float code;

    if (raw == 0) {
        return -1;
    }
    t_k = (float)temp_mc / 1000.0f + DRV_ADC_MON_KELVIN_TO_C;
    /* R = R25 * exp(B * (1/T - 1/T0)); node = Vpu * R / (Rpu + R). */
    r_ntc = (float)DRV_ADC_MON_NTC_R25_OHM *
            expf((float)DRV_ADC_MON_NTC_BETA_K *
                 (1.0f / t_k - 1.0f / DRV_ADC_MON_NTC_T0_K));
    v_node_mv = (float)DRV_ADC_MON_NTC_V_PULLUP_MV * r_ntc /
                ((float)DRV_ADC_MON_NTC_R_PULLUP_OHM + r_ntc);
    code = v_node_mv * (float)DRV_ADC_MON_RAW_FULL_SCALE /
           (float)DRV_ADC_MON_VREF_MV;
    if (code < 1.0f || code >= (float)(DRV_ADC_MON_RAW_FULL_SCALE - 1u)) {
        return -1;
    }
    *raw = (uint16_t)(code + 0.5f);
    return 0;
}

int Drv_AdcMon_ReadPaTemp(int32_t *temp_mc) {
    uint32_t raw;
    float    v_node_mv;
    float    r_ntc;
    float    t_c;

    if (temp_mc == 0 || !adc_mon_scan_usable()) {
        return -1;
    }
    raw = s_scan[DRV_ADC_MON_PA_NTC];
    /* raw 0 = NTC shorted to GND; top of range = NTC open or Vnode at/over
     * Vref (the 5 V divider leaves the ADC span below about -30 C). */
    if (raw == 0u || raw >= (DRV_ADC_MON_RAW_FULL_SCALE - 1u)) {
        return -1;
    }
    v_node_mv = (float)raw * (float)DRV_ADC_MON_VREF_MV /
                (float)DRV_ADC_MON_RAW_FULL_SCALE;
    r_ntc = (float)DRV_ADC_MON_NTC_R_PULLUP_OHM * v_node_mv /
            ((float)DRV_ADC_MON_NTC_V_PULLUP_MV - v_node_mv);
    t_c = 1.0f / (1.0f / DRV_ADC_MON_NTC_T0_K +
                  logf(r_ntc / (float)DRV_ADC_MON_NTC_R25_OHM) /
                      (float)DRV_ADC_MON_NTC_BETA_K) -
          DRV_ADC_MON_KELVIN_TO_C;
    *temp_mc = (int32_t)(t_c * 1000.0f);
    return 0;
}
