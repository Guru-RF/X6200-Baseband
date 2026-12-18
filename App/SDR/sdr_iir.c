#include "sdr_iir.h"

#include <math.h>
#include <stddef.h>

#include "sdr_iir_prototypes.h"
#include "sdr_common.h"

static const float *prototype_select(SdrIirFamily family, SdrIirType type,
                                     uint8_t stages, float *stop_edge,
                                     float *noise_norm, float *level_att_db,
                                     const float **noise_table)
{
    const uint32_t count = (uint32_t)(sizeof(sdr_iir_protos) /
                                      sizeof(sdr_iir_protos[0]));
    const SdrIirProto *entry = 0;
    for (uint32_t index = 0u; index < count; ++index) {
        if (sdr_iir_protos[index].family == family &&
            sdr_iir_protos[index].stages == stages) {
            entry = &sdr_iir_protos[index];
            break;
        }
    }
    if (entry == 0) {
        return 0;
    }

    *level_att_db = entry->level_att_db;
    if (type == SDR_IIR_TYPE_LPF) {
        *stop_edge = entry->stop_edge_lpf;
        *noise_norm = entry->noise_norm_lpf;
        *noise_table = entry->noise_lpf;
        return entry->lpf;
    }
    *stop_edge = entry->stop_edge_hpf;
    *noise_norm = entry->noise_norm_hpf;
    *noise_table = entry->noise_hpf;
    return entry->hpf;
}

static int design_sections(const float *proto, uint8_t stages, double omega_c,
                           double fs, float32_t *coeffs)
{
    const double k_bilinear = 2.0 * fs;
    const double omega_c2 = omega_c * omega_c;
    const double k2 = k_bilinear * k_bilinear;

    for (uint8_t stage = 0u; stage < stages; ++stage) {
        const float *section = proto + stage * 6u;
        const double b0 = (double)section[0];
        const double b1 = (double)section[1];
        const double b2 = (double)section[2];
        const double a0 = (double)section[3];
        const double a1 = (double)section[4];
        const double a2 = (double)section[5];

        /* H(s/omega_c): multiply by omega_c^2 to keep integer powers. */
        const double B0 = b0 * omega_c2;
        const double B1 = b1 * omega_c;
        const double B2 = b2;
        const double A0 = a0 * omega_c2;
        const double A1 = a1 * omega_c;
        const double A2 = a2;

        /* Bilinear transform s = 2*Fs*(z-1)/(z+1). */
        const double N2 = B0 + B1 * k_bilinear + B2 * k2;
        const double N1 = 2.0 * B0 - 2.0 * B2 * k2;
        const double N0 = B0 - B1 * k_bilinear + B2 * k2;
        const double D2 = A0 + A1 * k_bilinear + A2 * k2;
        const double D1 = 2.0 * A0 - 2.0 * A2 * k2;
        const double D0 = A0 - A1 * k_bilinear + A2 * k2;

        if (D2 == 0.0) {
            return SDR_IIR_ERR_RANGE;
        }

        const double inv_d2 = 1.0 / D2;
        float32_t *out = coeffs + stage * SDR_IIR_COEFFS_PER_STAGE;
        out[0] = (float32_t)(N2 * inv_d2);
        out[1] = (float32_t)(N1 * inv_d2);
        out[2] = (float32_t)(N0 * inv_d2);
        /* CMSIS DF1 expects negated denominator coefficients. */
        out[3] = (float32_t)(-D1 * inv_d2);
        out[4] = (float32_t)(-D0 * inv_d2);
    }

    return SDR_IIR_OK;
}

/* Cascade |H|^2 at z^-1 = cos(w) - j*sin(w), from the stored coefficients. */
static double cascade_power(const float32_t *coeffs, uint8_t stages,
                            double cw, double sw)
{
    const double c2 = cw * cw - sw * sw;
    const double s2 = 2.0 * cw * sw;
    double num = 1.0;
    double den = 1.0;

    for (uint8_t stage = 0u; stage < stages; ++stage) {
        const float32_t *section = coeffs + stage * SDR_IIR_COEFFS_PER_STAGE;
        const double b0 = (double)section[0];
        const double b1 = (double)section[1];
        const double b2 = (double)section[2];
        const double a1 = (double)section[3];
        const double a2 = (double)section[4];

        const double nr = b0 + b1 * cw + b2 * c2;
        const double ni = -(b1 * sw + b2 * s2);
        const double dr = 1.0 - a1 * cw - a2 * c2;
        const double di = a1 * sw + a2 * s2;

        num *= nr * nr + ni * ni;
        den *= dr * dr + di * di;
    }

    return den > 0.0 ? num / den : 0.0;
}

static double response_power_at(const float32_t *coeffs, uint8_t stages,
                                float fs_hz, float f_hz)
{
    const double w = 2.0 * M_PI * (double)f_hz / (double)fs_hz;
    return cascade_power(coeffs, stages, cos(w), sin(w));
}

/* Frequency where |H|, relative to the type's passband reference, reaches
 * level_db (negative).  LPF falls through the level, HPF rises through it. */
static float response_level_hz(SdrIirType type, const float32_t *coeffs,
                               uint8_t stages, float fs_hz, float level_db)
{
    const double target = pow(10.0, (double)level_db / 20.0);
    const double ref_pow = type == SDR_IIR_TYPE_LPF
                               ? cascade_power(coeffs, stages, 1.0, 0.0)
                               : cascade_power(coeffs, stages, -1.0, 0.0);
    double lo = 0.0;
    double hi = 0.5 * (double)fs_hz;

    if (!(ref_pow > 0.0)) {
        return 0.0f;
    }

    for (uint8_t i = 0u; i < 32u; ++i) {
        const double mid = 0.5 * (lo + hi);
        const double ratio = sqrt(response_power_at(coeffs, stages, fs_hz,
                                                     (float)mid) / ref_pow);
        if (type == SDR_IIR_TYPE_LPF ? ratio > target : ratio < target) {
            lo = mid;
        } else {
            hi = mid;
        }
    }

    return (float)(0.5 * (lo + hi));
}

static int fill_response(SdrIirType type, const float32_t *coeffs,
                         uint8_t stages, float fs_hz, double omega_c,
                         double stop_edge, float level_att_db,
                         float noise_bw_hz, SdrIirResponse *info)
{
    const double fs = (double)fs_hz;

    info->f_ref_hz = (float)(fs / M_PI * atan(omega_c / (2.0 * fs)));
    info->f_stop_hz = (float)(fs / M_PI * atan(stop_edge * omega_c / (2.0 * fs)));
    info->noise_bw_hz = noise_bw_hz;
    info->level_gain_db = -level_att_db;

    if (type == SDR_IIR_TYPE_LPF) {
        const double ref_pow = cascade_power(coeffs, stages, 1.0, 0.0);
        const double band_pow = response_power_at(coeffs, stages, fs_hz,
                                                  noise_bw_hz);
        info->enbw_gain_db = (ref_pow > 0.0 && band_pow > 0.0)
                                 ? Sdr_Lin2Db((float)sqrt(band_pow / ref_pow))
                                 : 0.0f;
    } else {
        info->enbw_gain_db = 0.0f;
    }

    info->level_hz = response_level_hz(type, coeffs, stages, fs_hz,
                                       info->level_gain_db);
    return SDR_IIR_OK;
}

/* Linear forward lookup of the normalized noise band B/Fs for a reference
 * frequency x = f_ref/Fs from the generated table. */
static float noise_table_b(const float *table, float x)
{
    const float step = SDR_IIR_NOISE_BW_MAX /
                       (float)(SDR_IIR_NOISE_TABLE_LEN - 1u);
    uint32_t lo = 0u;
    uint32_t hi = SDR_IIR_NOISE_TABLE_LEN - 1u;

    if (x <= 0.0f) {
        return 0.0f;
    }
    if (x >= SDR_IIR_NOISE_BW_MAX) {
        return SDR_IIR_NOISE_BW_MAX;
    }
    while (hi - lo > 1u) {
        uint32_t mid = (lo + hi) / 2u;

        if (table[mid] <= x) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    float dx = table[hi] - table[lo];
    float t = (dx > 0.0f) ? (x - table[lo]) / dx : 0.0f;

    return ((float)lo + t) * step;
}

/* Cubic Hermite lookup of x = f_ref/Fs for a normalized target B/Fs from the
 * uniform-node table. The table values are smooth and monotone; the interior
 * slopes use central differences and the ends one-sided quadratic slopes. */
static float noise_table_x(const float *table, float norm_b)
{
    const float step = SDR_IIR_NOISE_BW_MAX /
                       (float)(SDR_IIR_NOISE_TABLE_LEN - 1u);
    const float inv_2h = 0.5f / step;
    float    pos;
    float    t;
    float    xm1;
    float    x0;
    float    x1;
    float    x2;
    float    d0;
    float    d1;
    float    t2;
    float    t3;
    uint32_t i;

    if (norm_b <= 0.0f) {
        return 0.0f;
    }
    if (norm_b >= SDR_IIR_NOISE_BW_MAX) {
        return 0.5f;
    }
    pos = norm_b / step;
    i   = (uint32_t)pos;
    if (i >= SDR_IIR_NOISE_TABLE_LEN - 1u) {
        i = SDR_IIR_NOISE_TABLE_LEN - 2u;
    }
    t  = pos - (float)i;
    x0 = table[i];
    x1 = table[i + 1u];
    xm1 = (i > 0u) ? table[i - 1u] : x0;
    x2  = (i + 2u < SDR_IIR_NOISE_TABLE_LEN) ? table[i + 2u] : x1;
    if (i == 0u) {
        d0 = (-3.0f * x0 + 4.0f * x1 - x2) * inv_2h;
    } else {
        d0 = (x1 - xm1) * inv_2h;
    }
    if (i + 2u >= SDR_IIR_NOISE_TABLE_LEN) {
        d1 = (3.0f * x1 - 4.0f * x0 + xm1) * inv_2h;
    } else {
        d1 = (x2 - x0) * inv_2h;
    }
    t2 = t * t;
    t3 = t2 * t;

    return (2.0f * t3 - 3.0f * t2 + 1.0f) * x0 +
           (t3 - 2.0f * t2 + t) * step * d0 +
           (-2.0f * t3 + 3.0f * t2) * x1 +
           (t3 - t2) * step * d1;
}

static int design_proto(SdrIirFamily family, const SdrIirSpec *spec,
                        float32_t *coeffs, uint8_t *num_stages,
                        SdrIirResponse *info)
{
    if (spec == 0 || coeffs == 0 || num_stages == 0) {
        return SDR_IIR_ERR_ARG;
    }
    if (spec->type != SDR_IIR_TYPE_LPF && spec->type != SDR_IIR_TYPE_HPF) {
        return SDR_IIR_ERR_ARG;
    }
    if (spec->edge != SDR_IIR_EDGE_PASSBAND &&
        spec->edge != SDR_IIR_EDGE_STOPBAND &&
        spec->edge != SDR_IIR_EDGE_NOISE_BW) {
        return SDR_IIR_ERR_ARG;
    }
    if (!(spec->fs_hz > 0.0f) || !(spec->f_edge_hz > 0.0f)) {
        return SDR_IIR_ERR_ARG;
    }
    /* tan(pi*f_edge/Fs) must remain finite; reject f_edge >= Fs/2. */
    if (spec->f_edge_hz >= 0.5f * spec->fs_hz) {
        return SDR_IIR_ERR_RANGE;
    }

    uint8_t stages = (uint8_t)spec->stages;
    float stop_edge = 0.0f;
    float noise_norm = 0.0f;
    float level_att_db = 0.0f;
    const float *noise_table = 0;
    const float *proto = prototype_select(family, spec->type, stages, &stop_edge,
                                          &noise_norm, &level_att_db,
                                          &noise_table);
    if (proto == 0) {
        return SDR_IIR_ERR_ARG;
    }

    const double fs = (double)spec->fs_hz;
    const double f_edge = (double)spec->f_edge_hz;
    double omega_c = 0.0;
    float noise_bw_hz = 0.0f;
    int rc;

    if (spec->edge == SDR_IIR_EDGE_NOISE_BW) {
        float x = noise_table_x(noise_table, (float)(f_edge / fs));

        omega_c = 2.0 * fs * tan(M_PI * (double)x);
        noise_bw_hz = spec->f_edge_hz;
        rc = design_sections(proto, stages, omega_c, fs, coeffs);
    } else {
        omega_c = 2.0 * fs * tan(M_PI * f_edge / fs);
        if (spec->edge == SDR_IIR_EDGE_STOPBAND) {
            omega_c /= (double)stop_edge;
        }
        rc = design_sections(proto, stages, omega_c, fs, coeffs);
        if (rc == SDR_IIR_OK && info != 0) {
            double a = omega_c / (2.0 * fs);
            float  x = (float)(atan(a) / M_PI);

            noise_bw_hz = noise_table_b(noise_table, x) * spec->fs_hz;
        }
    }
    if (rc != SDR_IIR_OK) {
        return rc;
    }

    *num_stages = stages;
    if (info != 0) {
        return fill_response(spec->type, coeffs, stages, spec->fs_hz, omega_c,
                             (double)stop_edge, level_att_db, noise_bw_hz, info);
    }
    return SDR_IIR_OK;
}

int Sdr_Iir_DesignCheby2Ex(const SdrIirSpec *spec, float32_t *coeffs,
                           uint8_t *num_stages, SdrIirResponse *info)
{
    return design_proto(SDR_IIR_FAMILY_CHEBY2, spec, coeffs, num_stages, info);
}

int Sdr_Iir_DesignCheby2(const SdrIirSpec *spec, float32_t *coeffs,
                         uint8_t *num_stages)
{
    return Sdr_Iir_DesignCheby2Ex(spec, coeffs, num_stages, 0);
}

int Sdr_Iir_DesignEllipEx(const SdrIirSpec *spec, float32_t *coeffs,
                          uint8_t *num_stages, SdrIirResponse *info)
{
    return design_proto(SDR_IIR_FAMILY_ELLIP, spec, coeffs, num_stages, info);
}

int Sdr_Iir_DesignEllip(const SdrIirSpec *spec, float32_t *coeffs,
                        uint8_t *num_stages)
{
    return Sdr_Iir_DesignEllipEx(spec, coeffs, num_stages, 0);
}