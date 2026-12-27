/* Host test for App/SDR/sdr_agc.c: with the AGC off, band noise and normal
 * signals must reach the DACs near the level the AGC gives them (with a 70 dB
 * off gain, noise and S5 were 23 dB under it: OpenX6X00 issue 587), and SLOW,
 * FAST and AUTO must keep their levels. Built against the real source; the IRQ
 * guards, the log, the event subscription, the spectrum's noise estimate and
 * the AM carrier are stand-ins. */
#include <math.h>
#include <stdio.h>
#include "app_event.h"
#include "bsp_log.h"
#include "drv_codec.h"
#include "sdr_agc.h"
#include "sdr_am.h"
#include "sdr_spectrum.h"

/* Band noise at the AGC input, dBFS RMS: 3 dB over the receiver's own, which
 * is -118.3 on a dummy load. */
#define NOISE_DB (-115.3)
/* Quiet enough for the gain ceiling of the AGC modes, 110 dB. */
#define QUIET_DB (-140.0)
/* Xiegu's base on the same radio and that band noise: its line output with the
 * AGC off is 14 dB under AUTO. */
#define XIEGU_OFF_DB (-14.0)

#define BLOCK  (DRV_CODEC_BLOCK_FRAMES / 2u) /* 24 kHz */
#define BLOCKS 9000                          /* 12 s: the noise tracker settles */

static double noise_db = NOISE_DB;

int App_Event_SubscribeRxCfg(AppEventRxCfgFn cb, void *user) { (void)cb; (void)user; return 0; }
int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{ (void)level; (void)tag; (void)fmt; return 0; }
bool  Sdr_Spectrum_Is_Noise_Valid(void) { return true; }
float Sdr_Spectrum_Get_Demod_Noise_Est_Db(void) { return (float)noise_db; }
float Sdr_AM_GetCarrierLevel(void) { return 0.0f; }

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* A 1 kHz tone at the S-meter levels, dBFS RMS at the AGC input with
 * OpenX6X00's default RF gain (63 of 100, 18.5 dB of attenuation). */
enum { NOISE_ONLY, S5, S7, S9, SIGNALS };
static const char *const signal_name[SIGNALS] = { "band noise", "S5", "S7", "S9" };
static const double      signal_db[SIGNALS]   = { -300.0, -115.5, -103.5, -91.5 };

typedef struct { double in, rms, peak; } Level; /* dBFS */

static double db(double x) { return 20.0 * log10(x); }

static double gauss(unsigned *seed)
{
    double u[2];

    for (int i = 0; i < 2; i++) {
        *seed = *seed * 1664525u + 1013904223u;
        u[i] = ((double)*seed + 1.0) / 4294967297.0;
    }
    return sqrt(-2.0 * log(u[0])) * cos(2.0 * M_PI * u[1]);
}

/* Runs one AGC mode on a signal over the noise; returns the levels of the
 * last two seconds. */
static Level run(SdrAgcMode mode, int signal)
{
    const double tone  = pow(10.0, signal_db[signal] / 20.0) * sqrt(2.0);
    const double noise = pow(10.0, noise_db / 20.0);
    double   in = 0.0, out = 0.0, peak = 0.0;
    unsigned seed = 1u, n = 0u;
    float    buf[BLOCK];

    Sdr_AGC_Init();
    Sdr_AGC_SetMode(mode);
    for (int b = 0; b < BLOCKS; b++) {
        const bool measure = b >= BLOCKS - 1500;

        for (unsigned k = 0; k < BLOCK; k++, n++) {
            buf[k] = (float)(tone * sin(2.0 * M_PI * (double)(n % 24u) / 24.0) + noise * gauss(&seed));
            in += measure ? (double)buf[k] * buf[k] : 0.0;
        }
        Sdr_AGC_Process(buf, BLOCK);
        for (unsigned k = 0; k < BLOCK && measure; k++) {
            out += (double)buf[k] * buf[k];
            peak = fmax(peak, fabs((double)buf[k]));
        }
    }
    n = 1500u * BLOCK;
    return (Level){ db(sqrt(in / n)), db(sqrt(out / n)), db(peak) };
}

int main(void)
{
    /* RMS levels of commit 5a669e2f, before the off gain changed. */
    static const struct { SdrAgcMode mode; const char *name; double rms[SIGNALS]; } on[] = {
        { SDR_AGC_SLOW, "slow", { -22.00, -19.07, -12.22, -8.83 } },
        { SDR_AGC_FAST, "fast", { -22.00, -19.07, -11.77, -8.67 } },
        { SDR_AGC_AUTO, "auto", { -22.00, -19.07, -11.78, -8.73 } },
    };
    /* The DAC scales of app_radio_state.c. */
    static const struct { const char *name; double scale_db; } dac[] = {
        { "host line", -10.0 }, { "speaker at volume 70", -41.0 }, { "speaker at volume 100", -26.0 },
    };
    Level agc[SIGNALS], l;

    for (unsigned m = 0; m < sizeof(on) / sizeof(on[0]); m++) {
        for (int s = 0; s < SIGNALS; s++) {
            agc[s] = run(on[m].mode, s);
            CHECK(fabs(agc[s].rms - on[m].rms[s]) < 0.2, "%s, %s: %.2f dBFS, was %.2f", on[m].name, signal_name[s],
                  agc[s].rms, on[m].rms[s]);
        }
        noise_db = QUIET_DB;
        l = run(on[m].mode, NOISE_ONLY);
        CHECK(fabs(l.rms - l.in - 110.0) < 0.2, "%s: gain ceiling %.2f dB, was 110", on[m].name, l.rms - l.in);
        noise_db = NOISE_DB;
    }

    for (int s = 0; s < SIGNALS; s++) { /* agc[] holds AUTO, the last mode above */
        l = run(SDR_AGC_OFF, s);
        CHECK(l.rms > agc[s].rms - 20.0, "off, %s: %.1f dBFS, %.1f dB under auto", signal_name[s], l.rms,
              agc[s].rms - l.rms);
        for (unsigned d = 0; d < sizeof(dac) / sizeof(dac[0]); d++) {
            CHECK(l.peak + dac[d].scale_db < 0.0, "off, %s: the %s DAC clips, peak %.1f dBFS", signal_name[s],
                  dac[d].name, l.peak + dac[d].scale_db);
        }
        if (s == NOISE_ONLY) {
            CHECK(fabs(l.rms - agc[s].rms - XIEGU_OFF_DB) < 3.0, "off, band noise: %.1f dB against auto, Xiegu's %.1f",
                  l.rms - agc[s].rms, XIEGU_OFF_DB);
        }
        /* The host's DEMOD stream divides the off gain out again. */
        CHECK(fabs(l.rms - l.in - db((double)Sdr_AGC_Get_Off_Gain_Lin())) < 0.01,
              "off, %s: %.2f dB applied, %.2f dB reported", signal_name[s], l.rms - l.in,
              db((double)Sdr_AGC_Get_Off_Gain_Lin()));
    }

    if (failures == 0) {
        printf("test_agc: all pass\n");
    }
    return failures != 0;
}
