/*
 * Host-side self-test for the codec output routing. Builds the real
 * Devices/drv_codec.c against a mock I2C bus that keeps the AIC3204 page 0 and
 * page 1 registers, then checks which DAC feeds each analog output and which
 * outputs are muted.
 *
 * The DEV-port USB codec stayed silent while LOR alone was driven (#10), so
 * the USB output is LOR and LOL together: both from the right DAC, both
 * unmuted, both at the driver gain the host Line-out byte asks for.
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "bsp_board.h"
#include "bsp_gpio.h"
#include "bsp_i2c_bus.h"
#include "bsp_log.h"
#include "bsp_time.h"
#include "drv_codec.h"
#include "i2s.h"
#include "main.h"

#define P1_OUT_POWER   0x09u
#define P1_HPL_ROUTE   0x0Cu
#define P1_HPR_ROUTE   0x0Du
#define P1_LOL_ROUTE   0x0Eu
#define P1_LOR_ROUTE   0x0Fu
#define P1_HPL_GAIN    0x10u
#define P1_HPR_GAIN    0x11u
#define P1_LOL_GAIN    0x12u
#define P1_LOR_GAIN    0x13u
#define P0_DAC_SETUP   0x3Fu
#define P0_DAC_MUTE    0x40u

#define OUT_MUTE       0x40u
#define ROUTE_D3       0x08u /* HPL, LOL: left DAC +. HPR, LOR: right DAC +. */
#define ROUTE_D4       0x10u /* LOL: right DAC -. HPR: left DAC -. */
#define POWER_LOL      0x08u
#define POWER_LOR      0x04u

DWT_Type         *DWT;
GPIO_TypeDef      g_test_gpiob;
I2S_HandleTypeDef hi2s3;

static uint8_t s_reg[2][128];
static uint8_t s_page;
static int     s_fail_reg = -1; /* page 1 register whose write fails */
static int     s_failures;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        s_failures++;
    }
}

int Bsp_I2c_WriteTimeout(BspI2cBus bus, uint8_t addr, const uint8_t *data,
                         size_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (bus != BSP_I2C_BUS_1 || addr != DRV_CODEC_ADDR7 || len < 2u) {
        return -2;
    }
    if (data[0] == 0x00u) {
        s_page = data[1];
        return 0;
    }
    if (s_page == 0u && data[0] == 0x01u && data[1] == 0x01u) {
        memset(s_reg, 0, sizeof(s_reg)); /* soft reset */
        return 0;
    }
    if (s_page == 1u && (int)data[0] == s_fail_reg) {
        return -5;
    }
    if (s_page <= 1u && len == 2u && data[0] < 128u) {
        s_reg[s_page][data[0]] = data[1];
    }
    return 0; /* pages 8 and 9 hold filter coefficients: accepted, not kept */
}

void Bsp_Gpio_Write(BspPin pin, GPIO_PinState state) {
    (void)pin;
    (void)state;
}

void Bsp_Time_DelayMs(uint32_t ms) {
    (void)ms;
}

void Bsp_Board_RfKill(void) {
}

int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...) {
    (void)level;
    (void)tag;
    (void)fmt;
    return 0;
}

HAL_StatusTypeDef HAL_I2SEx_TransmitReceive_DMA(I2S_HandleTypeDef *hi2s,
                                                const uint16_t *tx,
                                                uint16_t *rx, uint16_t size) {
    (void)hi2s;
    (void)tx;
    (void)rx;
    (void)size;
    return HAL_OK;
}

HAL_StatusTypeDef HAL_I2S_DMAStop(I2S_HandleTypeDef *hi2s) {
    (void)hi2s;
    return HAL_OK;
}

static int out_gain_db(uint8_t reg) {
    int v = s_reg[1][reg] & 0x3F;

    return v >= 32 ? v - 64 : v;
}

/* True when the line output passes the right (receive/speaker) DAC and
 * nothing from the left (host/microphone) DAC. */
static bool lol_hears_right_dac_only(void) {
    return (s_reg[1][P1_OUT_POWER] & POWER_LOL) != 0u &&
           (s_reg[1][P1_LOL_ROUTE] & ROUTE_D4) != 0u &&
           (s_reg[1][P1_LOL_ROUTE] & ROUTE_D3) == 0u &&
           (s_reg[1][P1_LOL_GAIN] & OUT_MUTE) == 0u;
}

static bool lor_hears_right_dac(void) {
    return (s_reg[1][P1_OUT_POWER] & POWER_LOR) != 0u &&
           (s_reg[1][P1_LOR_ROUTE] & ROUTE_D3) != 0u &&
           (s_reg[1][P1_LOR_GAIN] & OUT_MUTE) == 0u;
}

int main(void) {
    /* The driver gains the host Line-out byte 0, 1, 15 and 36 ask for
     * (App/app_radio.c usb_lor_gain: byte + 8, held at +29 dB). */
    static const int8_t gains[] = { 8, 9, 23, 29 };

    check(Drv_Codec_Init() == 0, "codec init");

    /* Routing after init. */
    check(s_reg[1][P1_LOL_ROUTE] == ROUTE_D4,
          "LOL is fed from the right DAC only (P1 R14 = 0x10)");
    check((s_reg[1][P1_LOL_ROUTE] & ROUTE_D3) == 0u,
          "LOL is off the left DAC, which carries the microphone in voice rec");
    check(s_reg[1][P1_LOR_ROUTE] == ROUTE_D3,
          "LOR is still fed from the right DAC (P1 R15 = 0x08)");
    check(s_reg[1][P1_HPR_ROUTE] == ROUTE_D3,
          "speaker/phones still on the right DAC (P1 R13 = 0x08)");
    check(s_reg[1][P1_HPL_ROUTE] == ROUTE_D3,
          "host out still on the left DAC (P1 R12 = 0x08)");
    check((s_reg[1][P1_OUT_POWER] & (POWER_LOL | POWER_LOR)) ==
              (POWER_LOL | POWER_LOR),
          "both line drivers powered");
    check((s_reg[0][P0_DAC_SETUP] & 0xC0u) == 0xC0u, "both DACs powered");
    check((s_reg[0][P0_DAC_MUTE] & 0x0Cu) == 0u, "neither DAC muted");

    /* The USB output at each Line-out gain: both pins live and equal. */
    for (unsigned i = 0; i < sizeof(gains) / sizeof(gains[0]); ++i) {
        check(Drv_Codec_SetUsbOutGain(gains[i]) == 0, "usb out gain write");
        check(lol_hears_right_dac_only(), "LOL unmuted on the right DAC");
        check(lor_hears_right_dac(), "LOR unmuted on the right DAC");
        check(out_gain_db(P1_LOL_GAIN) == gains[i], "LOL at the Line-out gain");
        check(out_gain_db(P1_LOR_GAIN) == gains[i], "LOR at the Line-out gain");
        check(s_reg[1][P1_LOL_GAIN] == s_reg[1][P1_LOR_GAIN],
              "LOL and LOR gain registers equal");
    }

    /* The speaker/phones and host drivers are not moved by the USB gain. */
    check(Drv_Codec_SetHPRGain(true, 5) == 0, "hpr gain write");
    check(Drv_Codec_SetHPLGain(true, 11) == 0, "hpl gain write");
    check(Drv_Codec_SetUsbOutGain(18) == 0, "usb out gain write");
    check(s_reg[1][P1_HPR_GAIN] == 5u, "speaker gain untouched");
    check(s_reg[1][P1_HPL_GAIN] == 11u, "host gain untouched");
    check(Drv_Codec_SetHPRGain(false, 5) == 0, "hpr mute write");
    check(lol_hears_right_dac_only() && lor_hears_right_dac(),
          "speaker mute leaves the USB output live");

    /* A failed write on either pin is reported, so the caller retries. */
    s_fail_reg = P1_LOL_GAIN;
    check(Drv_Codec_SetUsbOutGain(20) != 0, "LOL write failure reported");
    s_fail_reg = P1_LOR_GAIN;
    check(Drv_Codec_SetUsbOutGain(20) != 0, "LOR write failure reported");
    s_fail_reg = -1;
    check(Drv_Codec_SetUsbOutGain(20) == 0, "usb out gain write after retry");
    check(s_reg[1][P1_LOL_GAIN] == 20u && s_reg[1][P1_LOR_GAIN] == 20u,
          "both pins at the retried gain");

    if (s_failures != 0) {
        printf("test_codec: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("test_codec: all pass\n");
    return 0;
}
