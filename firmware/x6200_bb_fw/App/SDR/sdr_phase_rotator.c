#include "sdr_phase_rotator.h"

#include <math.h>

#include <arm_math.h>

#include "board_config.h"

#define SDR_PHASE_ROTATOR_STAGES       4u
#define SDR_PHASE_ROTATOR_COEFF_STRIDE 5u
#define SDR_PHASE_ROTATOR_STATE_STRIDE 4u

static const float k_rotator_freq_hz[SDR_PHASE_ROTATOR_STAGES] = {
    200.0f, 350.0f, 500.0f, 700.0f,
};

static float s_coeffs[SDR_PHASE_ROTATOR_STAGES * SDR_PHASE_ROTATOR_COEFF_STRIDE]
    __attribute__((aligned(32)));
static float s_state[SDR_PHASE_ROTATOR_STAGES * SDR_PHASE_ROTATOR_STATE_STRIDE]
    __attribute__((aligned(32)));
static arm_biquad_casd_df1_inst_f32 s_inst;

void Sdr_PhaseRotator_Init(void)
{
    float fs_hz = (float)BOARD_AUDIO_SAMPLE_RATE_HZ;

    for (uint32_t stage = 0u; stage < SDR_PHASE_ROTATOR_STAGES; stage++) {
        float k = tanf((float)M_PI * k_rotator_freq_hz[stage] / fs_hz);
        float a = (k - 1.0f) / (k + 1.0f);
        float *coeff = &s_coeffs[stage * SDR_PHASE_ROTATOR_COEFF_STRIDE];

        coeff[0] = a;
        coeff[1] = 1.0f;
        coeff[2] = 0.0f;
        /* CMSIS DF1 expects negated denominator coefficients. */
        coeff[3] = -a;
        coeff[4] = 0.0f;
    }

    arm_biquad_cascade_df1_init_f32(&s_inst, SDR_PHASE_ROTATOR_STAGES,
                                    s_coeffs, s_state);
    Sdr_PhaseRotator_Reset();
}

void Sdr_PhaseRotator_Reset(void)
{
    arm_fill_f32(0.0f, s_state,
                 SDR_PHASE_ROTATOR_STAGES * SDR_PHASE_ROTATOR_STATE_STRIDE);
}

void Sdr_PhaseRotator_Process(float *audio, uint32_t size)
{
    if (audio == 0 || size == 0u) {
        return;
    }

    arm_biquad_cascade_df1_f32(&s_inst, audio, audio, size);
}
