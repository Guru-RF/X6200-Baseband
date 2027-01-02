#include "sdr_rds.h"

#include <string.h>

#include "app_event.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "bsp_time.h"
#include "drv_codec.h"
#include "sdr_rds_filters.h"

#define LOG_TAG "app.sdr.rds"

/* Multiplex at 192 kHz in, the subcarrier's baseband at 24 kHz after the band
 * filter. */
#define RDS_IN_SIZE (DRV_CODEC_BLOCK_FRAMES * 4u)
#define RDS_BB_SIZE (RDS_IN_SIZE / SDR_RDS_DECIM)

/* Samples kept from the block before, for the filters to start on. */
#define RDS_IN_HIST (SDR_RDS_BAND_TAPS - SDR_RDS_DECIM)
#define RDS_BB_HIST (SDR_RDS_SYMBOL_TAPS - 1u)

/* The FPGA decimation from which the decoder runs (see sdr_rds.h). */
#define RDS_MIN_FFTDEC 1u

/* Bit clock. 1187.5 bit/s make one 24 kHz sample 19/384 of a bit. There is no
 * timing loop: RDS_PHASES decoders, spaced evenly over the bit, each read every
 * bit at their own instant, and the ones that sit on the bits deliver. They take
 * turns, at most one per sample. */
#define RDS_BIT_TICKS    384u
#define RDS_SAMPLE_TICKS 19u
#define RDS_PHASES       8u
#define RDS_PHASE_TICKS  (RDS_BIT_TICKS / RDS_PHASES)

/* A group is four blocks of 26 bits: 16 data bits and a 10-bit check word, which
 * has the block's offset word added. Dividing a good block by the polynomial
 * leaves that offset word. */
#define RDS_BLOCK_BITS   26u
#define RDS_BLOCK_MASK   ((1u << RDS_BLOCK_BITS) - 1u)
#define RDS_CHECK_BITS   10u
#define RDS_CHECK_POLY   0x5B9u
#define RDS_OFFSET_A     0x0FCu
#define RDS_OFFSET_B     0x198u
#define RDS_OFFSET_C     0x168u
#define RDS_OFFSET_C_ALT 0x350u /* third block of a version B group */
#define RDS_OFFSET_D     0x1B4u

/* Neighbouring decoders deliver the same group within a bit of each other. The
 * next one cannot end before a whole group later. */
#define RDS_GROUP_TURNS (4u * RDS_BLOCK_BITS * RDS_PHASES)
#define RDS_SAME_GROUP  (RDS_GROUP_TURNS / 2u)

/* Second block: group type and version in bits 15..11. */
#define RDS_TYPE(b)   ((b) >> 11)
#define RDS_VERSION_B 0x0800u
#define RDS_TYPE_0A   0u /* programme name, two characters per group */
#define RDS_TYPE_0B   1u
#define RDS_TYPE_4A   8u /* clock time and date */

/* Modified Julian Day of 2026-01-01 and 2099-12-31. A date before this firmware
 * is a station without a set clock; all zeros is its way to say so. */
#define RDS_MJD_MIN 61041u
#define RDS_MJD_MAX 88068u
/* Modified Julian Day of 2000-03-01: counted from there, leap days end a year. */
#define RDS_MJD_MARCH_2000 51604u
/* Local time is at most 14 hours from UTC. */
#define RDS_OFFSET_MAX 28u

/* Stations repeat the time every minute. Dropped after a day, long before the
 * millisecond counter wraps and an old time would look new. */
#define RDS_CLOCK_MAX_AGE_MS (24u * 60u * 60u * 1000u)

_Static_assert(RDS_BB_SIZE % SDR_RDS_TURN_SIZE == 0u,
               "the subcarrier table must restart with every block");
_Static_assert(RDS_PHASE_TICKS > RDS_SAMPLE_TICKS,
               "at most one decoder may be due per sample");

typedef struct {
    float    i; /* the bit before */
    float    q;
    uint32_t block[4]; /* the last 104 bits, one 26-bit block per word */
} RdsDecoder;

static float s_in[RDS_IN_HIST + RDS_IN_SIZE] __attribute__((aligned(32)));
static float s_bb_i[RDS_BB_HIST + RDS_BB_SIZE] __attribute__((aligned(32)));
static float s_bb_q[RDS_BB_HIST + RDS_BB_SIZE] __attribute__((aligned(32)));

/* Written by the I2S ISR, or from the main loop with that ISR masked. The host
 * link reads s_status and s_clock_ms in the I2C3 ISR, which can interrupt the
 * I2S one, so those two are only written with both masked. */
static volatile bool s_run;
static uint32_t      s_ticks;
static uint32_t      s_phase;
static uint32_t      s_since_group; /* decoder turns, stops at RDS_SAME_GROUP */
static RdsDecoder    s_decoder[RDS_PHASES];
static char          s_name[SDR_RDS_NAME_LEN];
static uint8_t       s_name_repeated; /* one bit per pair of characters */
static uint32_t      s_clock_ms;
static SdrRdsStatus  s_status;

/* Two products that share a factor: sum(c * a) and sum(c * b). */
static inline void dot_pair(const float *c, const float *a, const float *b,
                            uint32_t n, float *sum_a, float *sum_b) {
    float ra = 0.0f;
    float rb = 0.0f;

    for (uint32_t k = 0u; k < n; k++) {
        ra += c[k] * a[k];
        rb += c[k] * b[k];
    }
    *sum_a = ra;
    *sum_b = rb;
}

static uint32_t check_remainder(uint32_t block) {
    for (uint32_t k = RDS_BLOCK_BITS - RDS_CHECK_BITS; k-- > 0u;) {
        if ((block & (1u << (k + RDS_CHECK_BITS))) != 0u) {
            block ^= RDS_CHECK_POLY << k;
        }
    }
    return block;
}

static void forget_station(void) {
    memset(&s_status, 0, sizeof(s_status));
    memset(s_name, 0, sizeof(s_name));
    s_name_repeated = 0u;
}

static void on_name(uint32_t pair, uint32_t chars) {
    char hi = (char)(chars >> 8);
    char lo = (char)(chars & 0xFFu);

    /* Some stations scroll text through the name. Report a name once all of it
     * came twice, so it is never half of one and half of the next. */
    if (s_name[2u * pair] != hi || s_name[2u * pair + 1u] != lo) {
        s_name[2u * pair]      = hi;
        s_name[2u * pair + 1u] = lo;
        s_name_repeated        = 0u;
        return;
    }
    s_name_repeated |= (uint8_t)(1u << pair);
    if (s_name_repeated == 0x0Fu) {
        memcpy(s_status.name, s_name, sizeof(s_status.name));
        s_status.name_known = true;
    }
}

static void on_clock(uint32_t b, uint32_t c, uint32_t d) {
    SdrRdsClock *clock  = &s_status.clock;
    uint32_t     mjd    = ((b & 0x3u) << 15) | (c >> 1);
    uint32_t     hour   = ((c & 0x1u) << 4) | (d >> 12);
    uint32_t     minute = (d >> 6) & 0x3Fu;
    uint32_t     offset = d & 0x1Fu;
    uint32_t     days;
    uint32_t     year;
    uint32_t     month;

    if (mjd < RDS_MJD_MIN || mjd > RDS_MJD_MAX || hour > 23u || minute > 59u ||
        offset > RDS_OFFSET_MAX) {
        return;
    }

    /* Years from 1 March, so a leap day comes last. 2000 to 2099 has no
     * exception to the rule of four. */
    days  = mjd - RDS_MJD_MARCH_2000;
    year  = (4u * days + 3u) / 1461u;
    days -= (1461u * year) / 4u;
    month = (5u * days + 2u) / 153u; /* 0 = March */

    clock->year   = (uint16_t)(2000u + year + (month >= 10u ? 1u : 0u));
    clock->month  = (uint8_t)(month < 10u ? month + 3u : month - 9u);
    clock->day    = (uint8_t)(days - (153u * month + 2u) / 5u + 1u);
    clock->hour   = (uint8_t)hour;
    clock->minute = (uint8_t)minute;
    clock->offset_half_hours =
        (int8_t)((d & 0x20u) != 0u ? -(int32_t)offset : (int32_t)offset);
    if (clock->received < UINT8_MAX) {
        clock->received++;
    }
    clock->known = true;
    s_clock_ms   = Bsp_Time_GetMs();
}

static void on_group(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (s_status.groups != 0u && a != s_status.pi) {
        /* Another station took over the frequency. */
        forget_station();
    }
    s_status.pi = (uint16_t)a;
    s_status.groups++;

    switch (RDS_TYPE(b)) {
    case RDS_TYPE_0A:
    case RDS_TYPE_0B:
        on_name(b & 0x3u, d);
        break;
    case RDS_TYPE_4A:
        on_clock(b, c, d);
        break;
    default:
        break;
    }
}

static void on_bit(RdsDecoder *dec, uint32_t bit) {
    uint32_t *w = dec->block;
    uint32_t  b;
    uint32_t  key;

    for (uint32_t k = 0u; k < 3u; k++) {
        w[k] = ((w[k] << 1) | (w[k + 1u] >> (RDS_BLOCK_BITS - 1u))) & RDS_BLOCK_MASK;
    }
    w[3] = ((w[3] << 1) | bit) & RDS_BLOCK_MASK;

    /* The last block first: most of the time that is the only one computed. */
    if (check_remainder(w[3]) != RDS_OFFSET_D ||
        check_remainder(w[0]) != RDS_OFFSET_A ||
        check_remainder(w[1]) != RDS_OFFSET_B) {
        return;
    }
    b = w[1] >> RDS_CHECK_BITS;
    if (check_remainder(w[2]) !=
        ((b & RDS_VERSION_B) != 0u ? RDS_OFFSET_C_ALT : RDS_OFFSET_C)) {
        return;
    }
    if (s_since_group < RDS_SAME_GROUP) {
        return;
    }
    s_since_group = 0u;
    key = Bsp_Irq_SaveLow();
    on_group(w[0] >> RDS_CHECK_BITS, b, w[2] >> RDS_CHECK_BITS,
             w[3] >> RDS_CHECK_BITS);
    Bsp_Irq_RestoreLow(key);
}

void Sdr_RDS_Process(const float *phase, float prev, uint32_t size) {
    float *in = &s_in[RDS_IN_HIST];
    float *bb_i = &s_bb_i[RDS_BB_HIST];
    float *bb_q = &s_bb_q[RDS_BB_HIST];

    if (!s_run || size != RDS_IN_SIZE) {
        return;
    }

    if (s_status.clock.known &&
        Bsp_Time_GetMs() - s_clock_ms > RDS_CLOCK_MAX_AGE_MS) {
        uint32_t key = Bsp_Irq_SaveLow();

        memset(&s_status.clock, 0, sizeof(s_status.clock));
        Bsp_Irq_RestoreLow(key);
    }

    /* The step in phase is the station's multiplex: audio, stereo, RDS. */
    for (uint32_t n = 0u; n < RDS_IN_SIZE; n++) {
        in[n] = phase[n] - prev;
        prev  = phase[n];
    }

    /* Filter the subcarrier out and turn it to 0 Hz. */
    for (uint32_t n = 0u; n < RDS_BB_SIZE; n++) {
        float c = sdr_rds_turn_cos[n % SDR_RDS_TURN_SIZE];
        float s = sdr_rds_turn_sin[n % SDR_RDS_TURN_SIZE];
        float i;
        float q;

        dot_pair(&s_in[n * SDR_RDS_DECIM], sdr_rds_band_i_coeffs,
                 sdr_rds_band_q_coeffs, SDR_RDS_BAND_TAPS, &i, &q);
        bb_i[n] = i * c + q * s;
        bb_q[n] = q * c - i * s;
    }

    for (uint32_t n = 0u; n < RDS_BB_SIZE; n++) {
        RdsDecoder *dec;
        float       i;
        float       q;
        uint32_t    bit;

        s_ticks += RDS_SAMPLE_TICKS;
        if (s_ticks < RDS_PHASE_TICKS) {
            continue;
        }
        s_ticks -= RDS_PHASE_TICKS;
        s_phase = (s_phase + 1u) % RDS_PHASES;
        if (s_since_group < RDS_SAME_GROUP) {
            s_since_group++;
        }

        dot_pair(sdr_rds_symbol_coeffs, &s_bb_i[n], &s_bb_q[n],
                 SDR_RDS_SYMBOL_TAPS, &i, &q);

        /* A one turns the pulse over against the bit before, a zero does not.
         * Comparing the two needs no carrier to be recovered. */
        dec    = &s_decoder[s_phase];
        bit    = (i * dec->i + q * dec->q < 0.0f) ? 1u : 0u;
        dec->i = i;
        dec->q = q;
        on_bit(dec, bit);
    }

    memmove(s_in, &s_in[RDS_IN_SIZE], RDS_IN_HIST * sizeof(s_in[0]));
    memmove(s_bb_i, &s_bb_i[RDS_BB_SIZE], RDS_BB_HIST * sizeof(s_bb_i[0]));
    memmove(s_bb_q, &s_bb_q[RDS_BB_SIZE], RDS_BB_HIST * sizeof(s_bb_q[0]));
}

void Sdr_RDS_Clear(void) {
    uint32_t key = Bsp_Irq_SaveLow();

    /* With the bits gone too, a group has to be received whole from here on: the
     * end of one cannot put the old station's name on the new one. */
    memset(s_decoder, 0, sizeof(s_decoder));
    s_since_group = RDS_SAME_GROUP;
    forget_station();
    Bsp_Irq_RestoreLow(key);
}

void Sdr_RDS_GetStatus(SdrRdsStatus *out) {
    uint32_t key = Bsp_Irq_SaveLow();

    *out = s_status;
    if (out->clock.known) {
        out->clock.age_ms = Bsp_Time_GetMs() - s_clock_ms;
    }
    Bsp_Irq_RestoreLow(key);
}

static void on_rx_cfg(const SdrRxCfg *cfg, void *user) {
    bool run = cfg->rx_mode == SDR_MOD_WFM && cfg->fftdec >= RDS_MIN_FFTDEC;

    (void)user;
    if (run != s_run) {
        s_run = run;
        Sdr_RDS_Clear();
    }
}

void Sdr_RDS_Init(void) {
    s_run = false;
    Sdr_RDS_Clear();
    if (App_Event_SubscribeRxCfg(on_rx_cfg, NULL) != 0) {
        LOG_ERROR("App_Event_SubscribeRxCfg failed");
    }
}
