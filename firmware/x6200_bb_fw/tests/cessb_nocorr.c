/*
 * sdr_cessb.c with the clipping correction left out, for
 * tx_chain_harness_nocorr: same drive, clipping decisions and delay, but both
 * correction filters return silence.  test_cessb_notch.py compares it with the
 * real chain to show what the correction is worth.
 *
 * The source is included here, not linked, so that the firmware file needs no
 * test switch.
 */
#include <arm_math.h>

static void no_correction(const arm_fir_instance_f32 *fir, const float32_t *in,
                          float32_t *out, uint32_t n)
{
    (void)fir;
    (void)in;
    arm_fill_f32(0.0f, out, n);
}

#define arm_fir_f32 no_correction
#include "../App/SDR/sdr_cessb.c"
