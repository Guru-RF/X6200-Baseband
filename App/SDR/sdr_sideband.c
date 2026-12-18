#include "sdr_sideband.h"

#include <arm_math.h>

#include "sdr_channel_filters.h"

/* Mirrored ring: new samples are written to both halves so any history window
 * reads contiguously; the chunk bound keeps a block from overwriting the oldest
 * tap needed by its first output. */
#define SIDEBAND_RING_SIZE   512u
#define SIDEBAND_MAX_DELAY   (2u * SDR_SSB_HILBERT_TAPS - 1u)
#define SIDEBAND_BLOCK_CHUNK (SIDEBAND_RING_SIZE - SIDEBAND_MAX_DELAY)

_Static_assert(SDR_SSB_DELAY <= SIDEBAND_MAX_DELAY,
               "delay line must fit the ring window");
_Static_assert(SIDEBAND_MAX_DELAY < SIDEBAND_RING_SIZE,
               "ring must cover the longest tap");

typedef struct {
    float32_t buf[2u * SIDEBAND_RING_SIZE];
    uint32_t  head;
} SdrSidebandRing;

/* The same rings are reused for TX (audio in the i ring); RX and TX never run
 * together and the history is cleared on a mode change. */
static struct {
    SdrSidebandRing i;
    SdrSidebandRing q;
} s_rings __attribute__((aligned(32)));

static void ring_append(SdrSidebandRing *ring, const float *x, uint32_t size)
{
    const uint32_t head = ring->head;
    uint32_t first = SIDEBAND_RING_SIZE - head;
    uint32_t rest = 0u;
    uint32_t next;

    if (first > size) {
        first = size;
    }
    if (size > first) {
        rest = size - first;
    }

    arm_copy_f32(x, ring->buf + head, first);
    arm_copy_f32(x, ring->buf + SIDEBAND_RING_SIZE + head, first);
    if (rest != 0u) {
        arm_copy_f32(x + first, ring->buf, rest);
        arm_copy_f32(x + first, ring->buf + SIDEBAND_RING_SIZE, rest);
    }

    next = head + size;
    if (next >= SIDEBAND_RING_SIZE) {
        next -= SIDEBAND_RING_SIZE;
    }
    ring->head = next;
}

static uint32_t ring_first(const SdrSidebandRing *ring, uint32_t size)
{
    uint32_t pos = ring->head + SIDEBAND_RING_SIZE - size;
    if (pos >= SIDEBAND_RING_SIZE) {
        pos -= SIDEBAND_RING_SIZE;
    }
    return pos;
}

static const float32_t *ring_base(const SdrSidebandRing *ring, uint32_t pos)
{
    if (pos < SIDEBAND_MAX_DELAY) {
        pos += SIDEBAND_RING_SIZE;
    }
    return ring->buf + pos;
}

void Sdr_Sideband_Init(void)
{
    Sdr_Sideband_Reset();
}

void Sdr_Sideband_Reset(void)
{
    arm_fill_f32(0.0f, s_rings.i.buf, 2u * SIDEBAND_RING_SIZE);
    arm_fill_f32(0.0f, s_rings.q.buf, 2u * SIDEBAND_RING_SIZE);
    s_rings.i.head = 0u;
    s_rings.q.head = 0u;
}

void Sdr_Sideband_Demod(const Sdr_IQ_Data *in, float *audio, bool lower)
{
    const uint32_t size = in->size;

    for (uint32_t done = 0u; done < size; ) {
        uint32_t len = size - done;
        uint32_t i_first;
        uint32_t q_first;

        if (len > SIDEBAND_BLOCK_CHUNK) {
            len = SIDEBAND_BLOCK_CHUNK;
        }

        ring_append(&s_rings.i, in->i + done, len);
        ring_append(&s_rings.q, in->q + done, len);

        i_first = ring_first(&s_rings.i, len);
        q_first = ring_first(&s_rings.q, len);

        for (uint32_t n = 0u; n < len; ++n) {
            uint32_t i_pos = i_first + n;
            uint32_t q_pos = q_first + n;
            const float32_t *i_base;
            const float32_t *q_base;
            float q_acc = 0.0f;
            float delayed;

            if (i_pos >= SIDEBAND_RING_SIZE) {
                i_pos -= SIDEBAND_RING_SIZE;
            }
            if (q_pos >= SIDEBAND_RING_SIZE) {
                q_pos -= SIDEBAND_RING_SIZE;
            }

            i_base = ring_base(&s_rings.i, i_pos);
            q_base = ring_base(&s_rings.q, q_pos);

            for (uint32_t m = 0u; m < SDR_SSB_HILBERT_TAPS; ++m) {
                q_acc += sdr_ssb_coeffs[m] * *(q_base - (2u * m + 1u));
            }

            delayed = *(i_base - SDR_SSB_DELAY);
            audio[done + n] = lower ? (delayed + q_acc) : (delayed - q_acc);
        }

        done += len;
    }
}

void Sdr_Sideband_Mod(const float *audio, Sdr_IQ_Data *out, bool lower)
{
    const uint32_t size = out->size;

    for (uint32_t done = 0u; done < size; ) {
        uint32_t len = size - done;
        uint32_t i_first;

        if (len > SIDEBAND_BLOCK_CHUNK) {
            len = SIDEBAND_BLOCK_CHUNK;
        }

        ring_append(&s_rings.i, audio + done, len);

        i_first = ring_first(&s_rings.i, len);

        for (uint32_t n = 0u; n < len; ++n) {
            uint32_t i_pos = i_first + n;
            const float32_t *i_base;
            float q_acc = 0.0f;

            if (i_pos >= SIDEBAND_RING_SIZE) {
                i_pos -= SIDEBAND_RING_SIZE;
            }

            i_base = ring_base(&s_rings.i, i_pos);

            for (uint32_t m = 0u; m < SDR_SSB_HILBERT_TAPS; ++m) {
                q_acc += sdr_ssb_coeffs[m] * *(i_base - (2u * m + 1u));
            }

            out->i[done + n] = *(i_base - SDR_SSB_DELAY);
            out->q[done + n] = lower ? -q_acc : q_acc;
        }

        done += len;
    }
}
