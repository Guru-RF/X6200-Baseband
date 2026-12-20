#ifndef X6200_RESEARCH_ADAPTER_H
#define X6200_RESEARCH_ADAPTER_H

#include "tx_dsp.h"
#include "tx_interpolation.h"
#include <stdatomic.h>

/* Portable integration contract only: no X6200 hook, register, RAM address,
 * clock setup or linker placement is implied by these declarations. */
#define TX_PORT_LAB_COOKIE UINT32_C(0x54584c42)
/* Local typed publication only (word 11 = cessb_kind); not an I2C layout. */
#define TX_PORT_CONFIG_WORDS 12u

/* Logical API modes, deliberately unrelated to OEM numeric mode encodings. */
typedef enum {
    TX_PORT_BYPASS,
    TX_PORT_VOICE_LSB,
    TX_PORT_VOICE_USB
} tx_port_mode;

typedef struct {
    bool transmitting;
    tx_port_mode mode;
    float sample_rate_hz;
    /* The added compressor is bypassed unless the caller has established
     * that OEM compression is bypassed at the selected hook. */
    bool oem_compressor_bypassed;
    /* Must stay false until factor, coefficient response, sample rate and
     * descriptor ABI of the intended interpolation hook are all verified.
     * The X6200 analysis currently establishes none of these for this table. */
    bool interpolation_contract_verified;
} tx_port_block;

/* Called only at an RX block boundary. Failure must leave the OEM filter
 * unchanged; success means both edges were installed together. The eventual
 * hardware adapter must prove this contract and the callback's time budget. */
typedef bool (*tx_port_filter_fn)(void *context, float low_hz, float high_hz);

typedef enum {
    TX_PORT_IDLE,
    TX_PORT_APPLIED,
    TX_PORT_REJECTED,
    TX_PORT_FILTER_FAILED,
    TX_PORT_RESTORED
} tx_port_result;

typedef struct {
    /* The publisher and processing context may run concurrently. Every field
     * is atomic, avoiding the C data race in a plain-struct seqlock. A failed
     * CAS returns immediately; no code spins in an audio callback. */
    _Atomic uint32_t sequence;
    _Atomic uint32_t words[TX_PORT_CONFIG_WORDS];
} tx_port_mailbox;

typedef struct {
    tx_dsp_state dsp;
    tx_interpolation_bank interpolation;
    tx_port_mailbox pending;
    tx_dsp_config baseline;
    tx_port_filter_fn filter;
    void *filter_context;
    tx_port_block block;
    uint32_t consumed_sequence;
    uint32_t applied, rejected;
    /* Debugger-only lab interlock, initialized to zero. No configuration or
     * wire decoder can set it. Check remains live at every sample call. */
    volatile uint32_t lab_arm;
    bool configured, customized_filter, have_block;
} tx_port;

/* baseline supplies explicit OEM rate/filter/scaling. Features
 * must be disabled. Initialize before sharing the object with another thread;
 * do not move it after init (private descriptors point into its own state).
 * This function configures private DSP state; it does not call the OEM filter.
 * X6200 analysis indicates 48kHz blocks. Pass 48000 explicitly for that work;
 * inherited defaults are X6100 references. Fixed 65-tap CESSB/32-sample delay
 * and 60-sample compressor windows have different time/response at 48kHz.
 * The opt-in TX_DSP_CESSB_BBFW_12K lane is accepted only for 12000 Hz blocks
 * (the x6200_bb_fw SSB-modulator rate); it is never applied at 48 kHz. */
bool tx_port_init(tx_port *port, const tx_dsp_config *baseline,
                  tx_port_filter_fn filter, void *context);

/* Typed desired configuration, unrelated to any stock I2C register layout.
 * Validate, publish all fields, then commit an even sequence. Multiple writers
 * may attempt publication; a busy mailbox returns false without waiting.
 * Sequence exhaustion returns false and requires quiescent reinitialization.
 * Publication never arms the lab interlock or immediately changes processing.
 * This is latest-desired-state delivery: a newer publication may replace an
 * older unconsumed one; callers can observe applied/rejected processing counts.
 * Read those counters only in the processing context or with the target halted. */
bool tx_port_publish(tx_port *port, const tx_dsp_config *config);

/* Call once before each block's sample loop, in the processing context. Mode,
 * PTT and rate transitions reset all private histories. Config is frozen during
 * TX; a complete publication is consumed only in RX while lab-armed and at the
 * requested sample rate. Disarm restores baseline filter on the next RX block
 * at the baseline rate. Active invalid samples reset both DSP and interpolation
 * histories and produce zero; disabled feature paths retain pass-through.
 * All sample calls and descriptor selection must run in this same context. */
tx_port_result tx_port_begin_block(tx_port *port, const tx_port_block *block);
void tx_port_audio(tx_port *port, float *sample);
void tx_port_iq(tx_port *port, float *i, float *q);

/* Candidate only: this 8x kernel/descriptor ABI has not been verified on X6200.
 * The caller must prove it before passing verified OEM descriptor identities.
 * It is never selected with the BBFW_12K lane (upstream interpolates 12->48). */
const void *tx_port_interpolator(tx_port *port, const void *oem_instance,
                                const void *oem_q, const void *oem_i);

#endif
