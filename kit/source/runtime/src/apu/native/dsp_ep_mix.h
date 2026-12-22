/*
 * Generic parameterised EP downmix (Stereo 5.0->2.0, Mono 5.0->1.0)
 * and Peak/RMS metering in exact DSP56300 fixed-point arithmetic.
 */

#ifndef APU_NATIVE_DSP_EP_MIX_H
#define APU_NATIVE_DSP_EP_MIX_H

#include "dsp56k_arith.h"
#include "dsp_params.h"

#define DSP_EP_BLOCK_SAMPLES 256u

typedef struct DspEpMeterOut {
    uint32_t peak_l;
    uint32_t peak_r;
    uint32_t rms_l;
    uint32_t rms_r;
} DspEpMeterOut;

/* Generic 5.0 -> 2.0 stereo downmix with optional config pre-scale.
 * ch_in[0..4] = {L, C, R, Ls, Rs}, each 256 24-bit words. */
void dsp_block_ep_stereo(const DspEpParams *ep,
                         const uint32_t *const ch_in[DSP_PARAMS_EP_CHANS],
                         uint32_t out_l[DSP_EP_BLOCK_SAMPLES],
                         uint32_t out_r[DSP_EP_BLOCK_SAMPLES],
                         bool apply_prescale,
                         uint32_t prescale_gain);

/* Generic 5.0 -> 1.0 mono downmix (duplicated to L and R). */
void dsp_block_ep_mono(const DspEpParams *ep,
                       const uint32_t *const ch_in[DSP_PARAMS_EP_CHANS],
                       uint32_t out_l[DSP_EP_BLOCK_SAMPLES],
                       uint32_t out_r[DSP_EP_BLOCK_SAMPLES],
                       bool apply_prescale,
                       uint32_t prescale_gain);

/* Compute 256-sample Peak (max |x|) and 23-bit binary-search RMS (sqrt(mean(x^2))). */
void dsp_block_ep_peak_rms(const uint32_t in_l[DSP_EP_BLOCK_SAMPLES],
                           const uint32_t in_r[DSP_EP_BLOCK_SAMPLES],
                           DspEpMeterOut *out);

#endif /* APU_NATIVE_DSP_EP_MIX_H */
