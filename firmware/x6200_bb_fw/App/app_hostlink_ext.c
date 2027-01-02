#include "app_hostlink_ext.h"

#include <string.h>

#include "app_scheduler.h"
#include "app_stream.h"
#include "app_telemetry.h"
#include "bsp_irq.h"
#include "bsp_log.h"
#include "bsp_memory.h"
#include "sdr_agc.h"
#include "sdr_cessb.h"
#include "sdr_cw.h"
#include "sdr_rds.h"
#include "sdr_tx.h"

#define LOG_TAG "app.hostlink_ext"

/* Extended register map (see app_hostlink_ext.h). */
#define HOSTLINK_EXT_MAGIC_ADDR   0x4000u
#define HOSTLINK_EXT_MAGIC_LEN    8u
#define HOSTLINK_EXT_CMD_ADDR     0x4100u
#define HOSTLINK_EXT_CMD_WORDS    64u
#define HOSTLINK_EXT_CMD_BYTES    (HOSTLINK_EXT_CMD_WORDS * 4u)

/* Layout revision, read-only and advertised to the host; a host uses the page
 * only when it understands this revision. */
#define HOSTLINK_EXT_LAYOUT_VERSION 1u

/* Info block, readable with the page closed: layout version, audio sample rate,
 * samples per audio frame. */
#define HOSTLINK_EXT_READ_ADDR    0x4008u
#define HOSTLINK_EXT_READ_WORDS   3u
#define HOSTLINK_EXT_READ_BYTES   (HOSTLINK_EXT_READ_WORDS * 4u)

/* RDS report, readable with the page closed (see app_hostlink_ext.h). */
#define HOSTLINK_EXT_RDS_ADDR    0x4200u
#define HOSTLINK_EXT_RDS_LAYOUT  1u
#define HOSTLINK_EXT_RDS_CLOCK   0x01u
#define HOSTLINK_EXT_RDS_NAME    0x02u

typedef struct __attribute__((packed)) {
    uint8_t  layout;
    uint8_t  flags;
    uint16_t pi;
    uint32_t groups;
    uint32_t clock_age_ms;
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    int8_t   offset_half_hours;
    uint8_t  clocks;
    char     name[SDR_RDS_NAME_LEN];
} HostlinkExtRds;
_Static_assert(sizeof(HostlinkExtRds) == 28u, "RDS report layout");

/* Command block word indexes (address 0x4100 + idx * 4). */
enum {
    HOSTLINK_EXT_CMD_IDX_TX_FILTER = 0,
    HOSTLINK_EXT_CMD_IDX_CESSB     = 1,
    HOSTLINK_EXT_CMD_IDX_CW_PEAK   = 2,
    HOSTLINK_EXT_CMD_IDX_STREAM    = 3,
    HOSTLINK_EXT_CMD_IDX_AUDIO     = 4,
    HOSTLINK_EXT_CMD_IDX_DEMOD_TAP = 5,
    HOSTLINK_EXT_CMD_IDX_TELEMETRY = 6,
    HOSTLINK_EXT_CMD_IDX_AGC       = 7,
};

/* Opens the page; a command block is ignored until this matches. */
static const uint8_t s_ext_magic[HOSTLINK_EXT_MAGIC_LEN] = {
    'R', '2', 'R', 'F', 'E', '_', 'F', 'W'
};

static const uint32_t s_info_words[HOSTLINK_EXT_READ_WORDS] = {
    HOSTLINK_EXT_LAYOUT_VERSION,
    APP_STREAM_SAMPLE_RATE_HZ,
    APP_STREAM_FRAME_SAMPLES,
};

static uint32_t          s_cmd_words_rx[HOSTLINK_EXT_CMD_WORDS] BSP_RAM_D1_BSS;
static uint32_t          s_cmd_words_shadow[HOSTLINK_EXT_CMD_WORDS] BSP_RAM_D1_BSS;
static volatile bool     s_magic_log_pending;
static volatile bool     s_cmd_words_dirty;
static volatile bool     s_ext_active;

static void hostlink_ext_tx_filter(uint32_t value);
static void hostlink_ext_cessb(uint32_t value);
static void hostlink_ext_cw_peak(uint32_t value);
static void hostlink_ext_audio(uint32_t value);
static void hostlink_ext_demod_tap(uint32_t value);
static void hostlink_ext_agc(uint32_t value);

static void (*const s_cmd_handlers[HOSTLINK_EXT_CMD_WORDS])(uint32_t) = {
    [HOSTLINK_EXT_CMD_IDX_TX_FILTER] = hostlink_ext_tx_filter,
    [HOSTLINK_EXT_CMD_IDX_CESSB]     = hostlink_ext_cessb,
    [HOSTLINK_EXT_CMD_IDX_CW_PEAK]   = hostlink_ext_cw_peak,
    [HOSTLINK_EXT_CMD_IDX_AUDIO]     = hostlink_ext_audio,
    [HOSTLINK_EXT_CMD_IDX_DEMOD_TAP] = hostlink_ext_demod_tap,
    [HOSTLINK_EXT_CMD_IDX_AGC]       = hostlink_ext_agc,
};

bool App_HostLinkExt_Write(uint16_t reg, const uint8_t *data, size_t len) {
    if (data == 0 || len == 0u) {
        return false;
    }

    if (reg == HOSTLINK_EXT_MAGIC_ADDR) {
        if (len != HOSTLINK_EXT_MAGIC_LEN) {
            LOG_DEBUG("ext magic rejected, len %u", (unsigned)len);
            return true;
        }
        if (memcmp(data, s_ext_magic, HOSTLINK_EXT_MAGIC_LEN) != 0) {
            LOG_DEBUG("ext magic mismatch");
            return true;
        }
        if (!s_ext_active) {
            s_ext_active        = true;
            s_magic_log_pending = true;
            App_Scheduler_Notify(APP_SCHED_EV_HOSTLINK_EXT);
        }
        return true;
    }

    if (reg >= HOSTLINK_EXT_CMD_ADDR &&
        reg < HOSTLINK_EXT_CMD_ADDR + HOSTLINK_EXT_CMD_BYTES) {
        size_t rel = (size_t)(reg - HOSTLINK_EXT_CMD_ADDR);
        bool   accepted = false;

        if ((reg & 3u) != 0u || (len & 3u) != 0u ||
            rel + len > HOSTLINK_EXT_CMD_BYTES) {
            LOG_DEBUG("ext cmd write rejected reg %u len %u",
                      (unsigned)reg, (unsigned)len);
            return true;
        }
        if (!s_ext_active) {
            LOG_DEBUG("ext cmd write ignored, page closed");
            return true;
        }
        for (size_t off = 0u; off < len; off += 4u) {
            uint32_t word;

            memcpy(&word, data + off, sizeof(word));
            if (word == 0xFFFFFFFFu) {
                LOG_DEBUG("ext cmd[%u] sentinel ignored",
                          (unsigned)((rel + off) / 4u));
                continue;
            }
            memcpy((uint8_t *)s_cmd_words_rx + rel + off, &word, sizeof(word));
            accepted = true;
        }
        if (accepted) {
            s_cmd_words_dirty = true;
            App_Scheduler_Notify(APP_SCHED_EV_HOSTLINK_EXT);
        }
        return true;
    }

    return false;
}

static void rds_report(HostlinkExtRds *out) {
    SdrRdsStatus rds;

    Sdr_RDS_GetStatus(&rds);
    out->layout = HOSTLINK_EXT_RDS_LAYOUT;
    out->flags  = (uint8_t)((rds.clock.known ? HOSTLINK_EXT_RDS_CLOCK : 0u) |
                            (rds.name_known ? HOSTLINK_EXT_RDS_NAME : 0u));
    out->pi     = rds.pi;
    out->groups = rds.groups;
    out->clock_age_ms      = rds.clock.age_ms;
    out->year              = rds.clock.year;
    out->month             = rds.clock.month;
    out->day               = rds.clock.day;
    out->hour              = rds.clock.hour;
    out->minute            = rds.clock.minute;
    out->offset_half_hours = rds.clock.offset_half_hours;
    out->clocks            = rds.clock.received;
    memcpy(out->name, rds.name, sizeof(out->name));
}

/* The part of a read-only block from reg on, as much as fits. */
static size_t read_block(const void *block, size_t size, size_t off,
                         uint8_t *dst, size_t cap) {
    size_t n = size - off;

    if (n > cap) {
        n = cap;
    }
    memcpy(dst, (const uint8_t *)block + off, n);
    return n;
}

size_t App_HostLinkExt_Read(uint16_t reg, uint8_t *dst, size_t cap) {
    if (dst == 0 || cap == 0u) {
        return 0u;
    }
    if (reg >= HOSTLINK_EXT_READ_ADDR &&
        reg < HOSTLINK_EXT_READ_ADDR + HOSTLINK_EXT_READ_BYTES) {
        return read_block(s_info_words, sizeof(s_info_words),
                          (size_t)(reg - HOSTLINK_EXT_READ_ADDR), dst, cap);
    }
    if (reg >= HOSTLINK_EXT_RDS_ADDR &&
        reg < HOSTLINK_EXT_RDS_ADDR + sizeof(HostlinkExtRds)) {
        HostlinkExtRds report;

        rds_report(&report);
        return read_block(&report, sizeof(report),
                          (size_t)(reg - HOSTLINK_EXT_RDS_ADDR), dst, cap);
    }
    return 0u;
}

/* TX filter: f_low is the HPF edge in bits 31..16, f_high the LPF edge in
 * 15..0, matching the base-block RX filter packing.  The setter validates the
 * band and logs the rejection. */
static void hostlink_ext_tx_filter(uint32_t value) {
    int32_t low  = (int16_t)(value >> 16);
    int32_t high = (int16_t)(value & 0xFFFFu);

    Sdr_Tx_SetFilterFreq((uint32_t)low, (uint32_t)high);
}

/* CESSB: bit0 = enable, bits 8..15 = level in 0.1 dB (0..60). */
static void hostlink_ext_cessb(uint32_t value) {
    bool     on;
    uint32_t tenths;

    on     = (value & 1u) != 0u;
    tenths = (value >> 8) & 0xFFu;
    if (tenths > 60u) {
        tenths = 60u;
    }

    Sdr_Cessb_SetParams(on, (float)tenths / 10.0f);
    LOG_DEBUG("cessb %s, level %u.%u dB", on ? "enabled" : "disabled",
              (unsigned)(tenths / 10u), (unsigned)(tenths % 10u));
}

/* CW peak: bit0 = enable, bits 8..15 = Q in 0.1 (clamped by the SDR setter). */
static void hostlink_ext_cw_peak(uint32_t value) {
    bool     on;
    uint32_t tenths;

    on     = (value & 1u) != 0u;
    tenths = (value >> 8) & 0xFFu;

    Sdr_CW_SetPeak(on, (float)tenths / 10.0f);
    LOG_DEBUG("cw peak %s, q %u.%u", on ? "enabled" : "disabled",
              (unsigned)(tenths / 10u), (unsigned)(tenths % 10u));
}

/* Stream audio routes: bit0 DEMOD, bit1 PLAY, bit2 MIC, bit3 TXIN. */
static void hostlink_ext_audio(uint32_t value) {
    App_Stream_SetHostAudioRoutes((uint8_t)(value & APP_STREAM_ROUTE_ALL));
}

/* Demod stream tap: bits 0..7, 0 = raw demodulated, 1 = processed audio. */
static void hostlink_ext_demod_tap(uint32_t value) {
    App_Stream_SetDemodTap((value & 0xFFu) == 1u ? APP_STREAM_TAP_AUDIO
                                                 : APP_STREAM_TAP_DEMOD);
}

/* AGC: bits 0..7 = noise threshold delta in dB (0..50, clamped); the remaining
 * bits are reserved for future AGC settings. */
static void hostlink_ext_agc(uint32_t value) {
    uint32_t db;

    db = value & 0xFFu;
    if (db > 50u) {
        db = 50u;
    }
    Sdr_AGC_SetNoiseDeltaDb((float)db);
    LOG_DEBUG("agc noise delta %u dB", (unsigned)db);
}

static void hostlink_ext_sync_stream_profile(void) {
    bool          custom;
    uint8_t       profile;
    AppStreamMode target_mode;

    custom = (s_cmd_words_shadow[HOSTLINK_EXT_CMD_IDX_STREAM] & 0xFFu) == 1u;
    profile = (s_cmd_words_shadow[HOSTLINK_EXT_CMD_IDX_TELEMETRY] & 0xFFu) == 1u
                  ? 1u
                  : 0u;

    if (profile == 1u && !custom) {
        LOG_WARN("stream/profile request held, profile 1 needs custom framing");
        return;
    }

    target_mode = custom ? APP_STREAM_MODE_CUSTOM : APP_STREAM_MODE_DEFAULT;
    if (profile == 1u) {
        if (App_Stream_GetMode() != target_mode) {
            App_Stream_SetMode(target_mode);
        }
        if (App_Telemetry_GetProfile() != 1u) {
            App_Telemetry_SetProfile(1u);
        }
        return;
    }

    if (App_Telemetry_GetProfile() != 0u) {
        App_Telemetry_SetProfile(0u);
    }
    if (App_Stream_GetMode() != target_mode) {
        App_Stream_SetMode(target_mode);
    }
}

static void hostlink_ext_task(void) {
    if (s_magic_log_pending) {
        s_magic_log_pending = false;
        LOG_INFO("ext protocol enabled");
    }

    if (s_cmd_words_dirty) {
        uint32_t snapshot[HOSTLINK_EXT_CMD_WORDS];
        bool     coupled_changed = false;
        uint32_t basepri = Bsp_Irq_SaveAudio();
        memcpy(snapshot, s_cmd_words_rx, sizeof(snapshot));
        s_cmd_words_dirty = false;
        Bsp_Irq_RestoreAudio(basepri);

        for (uint32_t i = 0; i < HOSTLINK_EXT_CMD_WORDS; ++i) {
            if (snapshot[i] == s_cmd_words_shadow[i]) {
                continue;
            }
            s_cmd_words_shadow[i] = snapshot[i];
            if (i == HOSTLINK_EXT_CMD_IDX_STREAM ||
                i == HOSTLINK_EXT_CMD_IDX_TELEMETRY) {
                coupled_changed = true;
                continue;
            }
            if (s_cmd_handlers[i] != 0) {
                s_cmd_handlers[i](snapshot[i]);
            }
        }
        if (coupled_changed) {
            hostlink_ext_sync_stream_profile();
        }
    }
}

int App_HostLinkExt_Init(void) {
    memset(s_cmd_words_rx, 0xFF, sizeof(s_cmd_words_rx));
    memset(s_cmd_words_shadow, 0xFF, sizeof(s_cmd_words_shadow));
    s_magic_log_pending = false;
    s_cmd_words_dirty   = false;
    s_ext_active        = false;

    return App_Scheduler_AddEvent(hostlink_ext_task, APP_SCHED_EV_HOSTLINK_EXT);
}
