/* Host harness for App/SDR/sdr_limiter.c.
 *
 * Reads raw float32 mono at 48 kHz, runs the real limiter in 64-sample blocks
 * (the codec block size), and writes raw float32. Only the platform edge is
 * stubbed: interrupts, logging and the event bus.
 *
 *   limiter_harness <in.f32> <out.f32>
 */
#include <stdint.h>
#include <stdio.h>

#include "app_event.h"
#include "bsp_log.h"
#include "sdr_limiter.h"

int App_Event_SubscribeRxTx(AppEventRxTxFn cb, void *user)
{
    (void)cb;
    (void)user;
    return 0;
}

int App_Event_SubscribeTxCfg(AppEventTxCfgFn cb, void *user)
{
    (void)cb;
    (void)user;
    return 0;
}

int Bsp_Log_Print(BspLogLevel level, const char *tag, const char *fmt, ...)
{
    (void)level;
    (void)tag;
    (void)fmt;
    return 0;
}

int main(int argc, char **argv)
{
    float buf[64];
    FILE *in;
    FILE *out;

    if (argc != 3) {
        fprintf(stderr, "usage: %s <in.f32> <out.f32>\n", argv[0]);
        return 2;
    }
    in = fopen(argv[1], "rb");
    if (in == 0) {
        perror(argv[1]);
        return 1;
    }
    out = fopen(argv[2], "wb");
    if (out == 0) {
        perror(argv[2]);
        fclose(in);
        return 1;
    }

    Sdr_Limiter_Init();
    for (;;) {
        size_t n = fread(buf, sizeof(buf[0]), sizeof(buf) / sizeof(buf[0]), in);
        if (n == 0u) {
            break;
        }
        Sdr_Limiter_Process(buf, (uint32_t)n);
        if (fwrite(buf, sizeof(buf[0]), n, out) != n) {
            perror(argv[2]);
            fclose(in);
            fclose(out);
            return 1;
        }
        if (n < sizeof(buf) / sizeof(buf[0])) {
            break;
        }
    }

    fclose(in);
    fclose(out);
    return 0;
}
