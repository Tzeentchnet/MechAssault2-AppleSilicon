/*
 * Native GP/EP DSP runtime integration facade.
 *
 * Selected ONLY when:
 *   1. RECOMP_APU_NATIVE_DSP is not 0 (default ON; 0 = kill switch), AND
 *   2. A valid .ndsp parameter file was loaded (RECOMP_APU_DSP_PARAMS or
 *      default "dsp_params.ndsp"), AND
 *   3. The loaded GP/EP PRAM 64-bit FNV-1a hash matches the parameter set.
 *
 * Otherwise returns false so the caller runs the DSP56300 interpreter.
 */

#ifndef APU_NATIVE_DSP_NATIVE_H
#define APU_NATIVE_DSP_NATIVE_H

#include "dsp_blocks.h"
#include "dsp_reverb.h"
#include "dsp_ep_mix.h"

#include <stdint.h>
#include <stdbool.h>

typedef void (*dsp_fifo_write_fn)(void *opaque, const uint8_t *ptr,
                                  unsigned index, size_t len);
typedef void (*dsp_ep_snoop_fn)(void *opaque, const uint32_t *words512);

typedef struct DspNativeCtx {
    bool enabled;
    bool params_loaded;
    DspParamSet params;

    uint64_t gp_cached_hash;
    bool     gp_hash_matched;
    uint32_t gp_ring_subframe; /* 0..15 (2 x 8 subframes = 512 samples) */

    uint64_t ep_cached_hash;
    bool     ep_hash_matched;
    uint32_t ep_decline;      /* why the last EP frame went to the interpreter (stats only):
                               * 0 none, 1 program hash, 2 output mode (Pro Logic, AC-3, boot), 3 layout */

    /* Set when a native frame met DSP memory it cannot handle exactly (a DMA
     * descriptor of an unknown form, ...). That frame is finished as well as it
     * can be, then native GP stays off for the session: the interpreter runs. */
    bool     gp_fault;

    DspDualBiquadState biquad_state[DSP_PARAMS_MAX_STAGES];
    DspCombState       comb_state[DSP_PARAMS_MAX_STAGES];
    DspXtalkState      xtalk_state[DSP_PARAMS_MAX_STAGES];
    DspDecimState      decim_state[DSP_PARAMS_MAX_STAGES];
    DspFdnReverbState  reverb_state[DSP_PARAMS_MAX_STAGES];
} DspNativeCtx;

/* Initialize context, reading RECOMP_APU_NATIVE_DSP (default on; 0 = off) and
 * RECOMP_APU_DSP_PARAMS (default "dsp_params.ndsp"). */
void dsp_native_init(DspNativeCtx *ctx);

/* Load parameters explicitly from a buffer or file (for tests / offline harness). */
bool dsp_native_load_params_file(DspNativeCtx *ctx, const char *path);
bool dsp_native_load_params_buffer(DspNativeCtx *ctx, const uint8_t *buf, size_t len);

/* Reset per-stage filter/delay state (called on GP/EP reset). */
void dsp_native_reset_gp(DspNativeCtx *ctx);
void dsp_native_reset_ep(DspNativeCtx *ctx);

/* Check whether loaded PRAM matches the extracted parameter set. */
bool dsp_native_gp_matches(DspNativeCtx *ctx, const uint32_t *pram, uint32_t pram_words);
bool dsp_native_ep_matches(DspNativeCtx *ctx, const uint32_t *pram, uint32_t pram_words);

/* Service the SuperExec GP doorbell command block in scratch memory.
 * Returns false if a PRAM reload command is pending (interpreter fallback). */
bool dsp_native_service_gp_doorbell(const DspParamSet *ps, DspMemView *mem);

/* Run one 32-sample GP frame natively. Returns false if hash does not match
 * or native DSP is disabled (caller falls back to interpreter). */
bool dsp_native_run_gp_frame(DspNativeCtx *ctx,
                             const uint32_t *pram, uint32_t pram_words,
                             DspMemView *mem);

/* Run one 256-sample EP frame natively (Stereo or Mono mode only; falls back
 * to interpreter for Pro Logic / AC-3 or hash mismatch). */
bool dsp_native_run_ep_frame(DspNativeCtx *ctx,
                             uint32_t *pram, uint32_t pram_words,
                             DspMemView *mem,
                             dsp_fifo_write_fn fifo_write,
                             dsp_ep_snoop_fn snoop_cb,
                             void *cb_opaque);

#endif /* APU_NATIVE_DSP_NATIVE_H */
