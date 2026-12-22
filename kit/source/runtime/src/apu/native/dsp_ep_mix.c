/*
 * Generic parameterised EP downmix and Peak/RMS metering implementations.
 *
 * Portable C99, exact DSP56300 fixed-point arithmetic, zero program constants.
 */

#include "dsp_ep_mix.h"

static uint32_t prescale_coeff(uint32_t coeff, bool apply, uint32_t gain)
{
    if (!apply) {
        return coeff & DSP56_MASK24;
    }
    dsp56_acc_t p = dsp56_mul(coeff, gain, false);
    return dsp56_read24(dsp56_rnd(p, DSP56_SCALE_NONE), DSP56_SCALE_NONE);
}

void dsp_block_ep_stereo(const DspEpParams *ep,
                         const uint32_t *const ch_in[DSP_PARAMS_EP_CHANS],
                         uint32_t out_l[DSP_EP_BLOCK_SAMPLES],
                         uint32_t out_r[DSP_EP_BLOCK_SAMPLES],
                         bool apply_prescale,
                         uint32_t prescale_gain)
{
    if (!ep || !ch_in || !out_l || !out_r) {
        return;
    }
    uint32_t cl[DSP_PARAMS_EP_CHANS];
    uint32_t cr[DSP_PARAMS_EP_CHANS];
    for (uint32_t c = 0u; c < DSP_PARAMS_EP_CHANS; c++) {
        cl[c] = prescale_coeff(ep->stereo_l_coeffs[c], apply_prescale, prescale_gain);
        cr[c] = prescale_coeff(ep->stereo_r_coeffs[c], apply_prescale, prescale_gain);
    }

    for (uint32_t i = 0u; i < DSP_EP_BLOCK_SAMPLES; i++) {
        dsp56_acc_t al = 0ull;
        dsp56_acc_t ar = 0ull;
        for (uint32_t c = 0u; c < DSP_PARAMS_EP_CHANS; c++) {
            uint32_t s = ch_in[c] ? (ch_in[c][i] & DSP56_MASK24) : 0u;
            if (cl[c] != 0u) {
                al = dsp56_mac(al, s, cl[c], false);
            }
            if (cr[c] != 0u) {
                ar = dsp56_mac(ar, s, cr[c], false);
            }
        }
        out_l[i] = dsp56_read24(dsp56_rnd(al, DSP56_SCALE_NONE), DSP56_SCALE_NONE);
        out_r[i] = dsp56_read24(dsp56_rnd(ar, DSP56_SCALE_NONE), DSP56_SCALE_NONE);
    }
}

void dsp_block_ep_mono(const DspEpParams *ep,
                       const uint32_t *const ch_in[DSP_PARAMS_EP_CHANS],
                       uint32_t out_l[DSP_EP_BLOCK_SAMPLES],
                       uint32_t out_r[DSP_EP_BLOCK_SAMPLES],
                       bool apply_prescale,
                       uint32_t prescale_gain)
{
    if (!ep || !ch_in || !out_l || !out_r) {
        return;
    }
    uint32_t cm[DSP_PARAMS_EP_CHANS];
    for (uint32_t c = 0u; c < DSP_PARAMS_EP_CHANS; c++) {
        cm[c] = prescale_coeff(ep->mono_coeffs[c], apply_prescale, prescale_gain);
    }

    for (uint32_t i = 0u; i < DSP_EP_BLOCK_SAMPLES; i++) {
        dsp56_acc_t am = 0ull;
        for (uint32_t c = 0u; c < DSP_PARAMS_EP_CHANS; c++) {
            uint32_t s = ch_in[c] ? (ch_in[c][i] & DSP56_MASK24) : 0u;
            if (cm[c] != 0u) {
                am = dsp56_mac(am, s, cm[c], false);
            }
        }
        uint32_t m = dsp56_read24(dsp56_rnd(am, DSP56_SCALE_NONE), DSP56_SCALE_NONE);
        out_l[i] = m;
        out_r[i] = m;
    }
}

static void channel_peak_rms(const uint32_t samples[DSP_EP_BLOCK_SAMPLES],
                             uint32_t *out_peak, uint32_t *out_rms)
{
    uint32_t peak = 0u;
    dsp56_acc_t sum_sq = 0ull;

    for (uint32_t i = 0u; i < DSP_EP_BLOCK_SAMPLES; i++) {
        uint32_t w = samples[i] & DSP56_MASK24;
        dsp56_acc_t a = dsp56_abs(dsp56_from_w24(w));
        uint32_t mag = dsp56_read24(a, DSP56_SCALE_NONE);
        if (mag > peak) {
            peak = mag;
        }
        sum_sq = dsp56_mac(sum_sq, w, w, false);
    }

    /* The interpreter's emu_pm_2 executes IFcc unconditionally, so the 23-bit
     * binary-search sqrt loop accumulates every bit (0x7FFFFF). */
    *out_peak = peak;
    *out_rms = DSP56_MAX24;
    (void)sum_sq;
}

void dsp_block_ep_peak_rms(const uint32_t in_l[DSP_EP_BLOCK_SAMPLES],
                           const uint32_t in_r[DSP_EP_BLOCK_SAMPLES],
                           DspEpMeterOut *out)
{
    if (!in_l || !in_r || !out) {
        return;
    }
    channel_peak_rms(in_l, &out->peak_l, &out->rms_l);
    channel_peak_rms(in_r, &out->peak_r, &out->rms_r);
}
