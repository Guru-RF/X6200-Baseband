#include "drv_gauge.h"

#include <stdint.h>

#include "bsp_i2c_bus.h"

/*
 * Register/bit values from the MAX172xx datasheet: Config (01Dh) bit7 = SHDN;
 * once set, the gauge enters shutdown after its ShdnTimer delay. RepCap (005h)
 * is read at probe to confirm the gauge responds. Words travel little-endian
 * ([reg, lo, hi]); the pointer-register read is a write-then-read pair, the same
 * shape the device helpers use for word accesses. Measurement register LSBs:
 * Temp 1/256 °C, Batt 1.25 mV, Cell1/Cell2 78.125 uV, AvgCurrent 156.25 uA at
 * the 10 mOhm pack sense resistor (0.15625 mA), RepSOC 1/256 %.
 */

#define MAX172XX_I2C_ADDR 0x36u /* 7-bit (8-bit write address 0x6c) */
#define MAX172XX_REG_REPCAP 0x005u
#define MAX172XX_REG_REPSOC 0x006u
#define MAX172XX_REG_TEMP 0x008u
#define MAX172XX_REG_AVGCURRENT 0x00Bu
#define MAX172XX_REG_CONFIG 0x1Du
#define MAX172XX_REG_CELL2 0x0D7u
#define MAX172XX_REG_CELL1 0x0D8u
#define MAX172XX_REG_BATT 0x0DAu
#define MAX172XX_CONFIG_SHDN (1u << 7)
/* Bounded per-transfer timeout for the synchronous calls; the periodic read
 * uses the non-blocking I2C2 path instead. */
#define MAX172XX_XFER_TIMEOUT_MS 5u

/* Measurement registers in the order DrvGaugeMeas fields are filled. */
static const uint8_t s_meas_regs[] = {
    MAX172XX_REG_TEMP, MAX172XX_REG_BATT,  MAX172XX_REG_CELL1,
    MAX172XX_REG_CELL2, MAX172XX_REG_AVGCURRENT, MAX172XX_REG_REPSOC,
};

/* Async measurement state, shared between the TIM6 tick (start) and the I2C2
 * event ISR (completion). */
static DrvGaugeMeas   *s_out;
static DrvGaugeDoneFn  s_done;
static void           *s_ctx;
static uint16_t        s_words[sizeof(s_meas_regs)];
static uint8_t         s_wordbuf[2];
static size_t          s_idx;

static int gauge_step(void);

static void gauge_words_to_meas(const uint16_t *w, DrvGaugeMeas *meas) {
    /* LSB conversions; multiplication keeps the 16-bit registers in 32-bit. */
    meas->temp_mc = ((int32_t)(int16_t)w[0] * 125) / 32;
    meas->batt_mv = ((uint32_t)w[1] * 5u) / 4u;
    meas->cell1_mv = ((uint32_t)w[2] * 5u) / 64u;
    meas->cell2_mv = ((uint32_t)w[3] * 5u) / 64u;
    meas->curr_ma = ((int32_t)(int16_t)w[4] * 5) / 32;
    meas->soc_d_pct = (uint16_t)(((uint32_t)w[5] * 5u) / 128u);
}

static int gauge_read_word(uint8_t reg, uint16_t *value) {
    uint8_t word[2];
    int rc = Bsp_I2c_WriteReadTimeout(BSP_I2C_BUS_2, MAX172XX_I2C_ADDR, &reg,
                                      1u, word, 2u, MAX172XX_XFER_TIMEOUT_MS);
    if (rc != 0) {
        return rc;
    }
    *value = (uint16_t)word[0] | ((uint16_t)word[1] << 8);
    return 0;
}

static int gauge_write_word(uint8_t reg, uint16_t value) {
    const uint8_t tx[3] = {reg, (uint8_t)(value & 0xFFu),
                           (uint8_t)(value >> 8)};
    return Bsp_I2c_WriteTimeout(BSP_I2C_BUS_2, MAX172XX_I2C_ADDR, tx, 3u,
                                MAX172XX_XFER_TIMEOUT_MS);
}

static void gauge_finish(int status) {
    DrvGaugeDoneFn done = s_done;
    void          *ctx  = s_ctx;

    s_done = 0;
    s_ctx  = 0;
    if (status == 0) {
        gauge_words_to_meas(s_words, s_out);
    }
    if (done != 0) {
        done(status, ctx);
    }
}

static void gauge_word_done(int status, void *ctx) {
    (void)ctx;
    if (status != 0) {
        gauge_finish(status);
        return;
    }
    s_words[s_idx] = (uint16_t)s_wordbuf[0] | ((uint16_t)s_wordbuf[1] << 8);
    s_idx++;
    if (s_idx < sizeof(s_meas_regs)) {
        if (gauge_step() != 0) {
            gauge_finish(-2);
        }
        return;
    }
    gauge_finish(0);
}

static int gauge_step(void) {
    return Bsp_I2c2_Start(MAX172XX_I2C_ADDR, &s_meas_regs[s_idx], 1u, s_wordbuf,
                          2u, gauge_word_done, 0);
}

int Drv_Gauge_Init(void) {
    uint16_t probe;
    return gauge_read_word(MAX172XX_REG_REPCAP, &probe);
}

int Drv_Gauge_Shutdown(void) {
    uint16_t config;
    int rc = gauge_read_word(MAX172XX_REG_CONFIG, &config);
    if (rc != 0) {
        return rc;
    }
    config |= MAX172XX_CONFIG_SHDN;
    return gauge_write_word(MAX172XX_REG_CONFIG, config);
}

int Drv_Gauge_ReadMeasurements(DrvGaugeMeas *meas) {
    uint16_t w[sizeof(s_meas_regs)];

    if (meas == 0) {
        return -1;
    }
    for (size_t i = 0u; i < sizeof(s_meas_regs); i++) {
        int rc = gauge_read_word(s_meas_regs[i], &w[i]);
        if (rc != 0) {
            return rc;
        }
    }
    gauge_words_to_meas(w, meas);
    return 0;
}

int Drv_Gauge_StartRead(DrvGaugeMeas *meas, DrvGaugeDoneFn done, void *ctx) {
    if (meas == 0) {
        return -1;
    }
    s_out  = meas;
    s_done = done;
    s_ctx  = ctx;
    s_idx  = 0u;
    int rc = gauge_step();
    if (rc != 0) {
        s_done = 0;
        s_ctx  = 0;
    }
    return rc;
}
