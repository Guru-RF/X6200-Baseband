#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * RDS, the data signal FM broadcast stations send on a 57 kHz subcarrier: the
 * station's clock time and its programme name. Wide FM receive only.
 *
 * Only groups whose four blocks all pass their check are used; nothing is
 * corrected, so a received time is either the one the station sent or absent.
 *
 * The decoder runs when the FPGA streams 192 kHz or less (host decimation 1 and
 * up, which wide FM holds at 1). At decimation 0 wide FM decimates 384 kHz by
 * itself and the processor time left for a decoder is not proven, so it rests
 * there and the status stays empty.
 */

#define SDR_RDS_NAME_LEN 8u

/* The last clock time received, in UTC. The minute began at the end of the
 * group that carried it, age_ms ago. */
typedef struct {
    bool     known;
    uint8_t  received;          /* how many since the station was tuned, to 255 */
    uint32_t age_ms;
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    int8_t   offset_half_hours; /* the station's local time minus UTC */
} SdrRdsClock;

/* What has arrived since the station was tuned. Zero where not known. */
typedef struct {
    uint32_t    groups;         /* complete groups received */
    uint16_t    pi;             /* programme identification, the station's code */
    bool        name_known;
    char        name[SDR_RDS_NAME_LEN]; /* as sent, not terminated */
    SdrRdsClock clock;
} SdrRdsStatus;

void Sdr_RDS_Init(void);

/* One block of unwrapped discriminator phase at 192 kHz, in radians; prev is
 * the phase before phase[0]. Called from Sdr_WFM_Demod, in the I2S DMA ISR. */
void Sdr_RDS_Process(const float *phase, float prev, uint32_t size);

/* Forget the station: the receiver was tuned elsewhere (main loop). */
void Sdr_RDS_Clear(void);

/* Snapshot for the host. Safe from any context. */
void Sdr_RDS_GetStatus(SdrRdsStatus *out);
