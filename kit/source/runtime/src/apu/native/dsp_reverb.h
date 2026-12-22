/*
 * Generic parameterised 2:1-decimated 4x4 FDN reverb + ramp sequencer.
 *
 * All delay line sizes, scratch offsets, LPF coefficients, matrix weights,
 * and ramp parameters come from DspFdnReverbParams and live XRAM state.
 */

#ifndef APU_NATIVE_DSP_REVERB_H
#define APU_NATIVE_DSP_REVERB_H

#include "dsp_blocks.h"

/* The reverb keeps all of its signal state in DSP memory; this only holds the
 * memory-safety bookkeeping. A pointer or descriptor read from X memory that
 * does not fit wholly inside X memory or a mixbuffer window is redirected to
 * `sink` and latches `fault` (the caller then stops native GP). */
#define DSP_REVERB_SINK_WORDS 64u

typedef struct DspFdnReverbState {
    uint32_t sink[DSP_REVERB_SINK_WORDS];
    bool     fault;
    bool     layout_checked; /* the stage's static XRAM layout was checked */
    bool     layout_ok;
} DspFdnReverbState;

void dsp_reverb_reset(DspFdnReverbState *state);
void dsp_block_fdn_reverb(DspMemView *mem, const DspGpStage *st,
                          const DspParamSet *ps, DspFdnReverbState *state,
                          uint32_t nsamples);

#endif /* APU_NATIVE_DSP_REVERB_H */
