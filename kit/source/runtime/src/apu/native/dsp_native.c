/*
 * Native GP/EP DSP runtime integration facade.
 *
 * Portable C99, zero platform headers, zero program-specific constants.
 */

#include "dsp_native.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd_le32_u8(const uint8_t *b)
{
    return (uint32_t)b[0] |
           ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) |
           ((uint32_t)b[3] << 24);
}

static uint64_t fnv1a_pram_ranges(const uint32_t *pram, uint32_t pram_words,
                                  const DspPramRange *ranges, uint32_t range_count)
{
    if (range_count == 0u) {
        return dsp56_fnv1a_pram(pram, pram_words);
    }
    uint64_t h = 1469598103934665603ULL;
    for (uint32_t r = 0u; r < range_count; r++) {
        uint32_t start = ranges[r].start;
        uint32_t count = ranges[r].count;
        for (uint32_t i = 0u; i < count; i++) {
            uint32_t idx = start + i;
            uint32_t w = (idx < pram_words) ? (pram[idx] & DSP56_MASK24) : 0u;
            h = (h ^ (uint64_t)w) * 1099511628211ULL;
        }
    }
    return h;
}

void dsp_native_init(DspNativeCtx *ctx)
{
    if (!ctx) {
        return;
    }
    memset(ctx, 0, sizeof(*ctx));

    /* Native is the sound path (1.2.2); RECOMP_APU_NATIVE_DSP=0 is the kill switch.
     * Without a matching .ndsp, or after a fault, the interpreter runs anyway. */
    const char *sw = getenv("RECOMP_APU_NATIVE_DSP");
    ctx->enabled = !(sw && *sw && atoi(sw) == 0);
    if (!ctx->enabled) {
        fprintf(stderr, "[APU-NATIVE] native sound off (RECOMP_APU_NATIVE_DSP=0); using the interpreter\n");
        return;
    }

    const char *path = getenv("RECOMP_APU_DSP_PARAMS");
    if (!path || !*path) {
        path = "dsp_params.ndsp";
    }
    ctx->params_loaded = dsp_params_load_file(&ctx->params, path);
    if (ctx->params_loaded) {
        fprintf(stderr, "[APU-NATIVE] loaded DSP parameters from %s (%u GP stages, EP=%u)\n",
                path, ctx->params.gp_num_stages, ctx->params.ep.valid);
    } else {
        fprintf(stderr, "[APU-NATIVE] parameter file %s unavailable or invalid; using interpreter fallback\n",
                path);
    }
}

bool dsp_native_load_params_file(DspNativeCtx *ctx, const char *path)
{
    if (!ctx) {
        return false;
    }
    ctx->params_loaded = dsp_params_load_file(&ctx->params, path);
    ctx->gp_cached_hash = 0ull;
    ctx->gp_hash_matched = false;
    ctx->ep_cached_hash = 0ull;
    ctx->ep_hash_matched = false;
    return ctx->params_loaded;
}

bool dsp_native_load_params_buffer(DspNativeCtx *ctx, const uint8_t *buf, size_t len)
{
    if (!ctx) {
        return false;
    }
    ctx->params_loaded = dsp_params_load_buffer(&ctx->params, buf, len);
    ctx->gp_cached_hash = 0ull;
    ctx->gp_hash_matched = false;
    ctx->ep_cached_hash = 0ull;
    ctx->ep_hash_matched = false;
    return ctx->params_loaded;
}

void dsp_native_reset_gp(DspNativeCtx *ctx)
{
    if (!ctx) {
        return;
    }
    ctx->gp_cached_hash = 0ull;
    ctx->gp_hash_matched = false;
    ctx->gp_ring_subframe = 0u;
    memset(ctx->biquad_state, 0, sizeof(ctx->biquad_state));
    memset(ctx->comb_state, 0, sizeof(ctx->comb_state));
    memset(ctx->xtalk_state, 0, sizeof(ctx->xtalk_state));
    memset(ctx->decim_state, 0, sizeof(ctx->decim_state));
    for (uint32_t i = 0u; i < DSP_PARAMS_MAX_STAGES; i++) {
        dsp_reverb_reset(&ctx->reverb_state[i]);
    }
}

void dsp_native_reset_ep(DspNativeCtx *ctx)
{
    if (!ctx) {
        return;
    }
    ctx->ep_cached_hash = 0ull;
    ctx->ep_hash_matched = false;
}

bool dsp_native_gp_matches(DspNativeCtx *ctx, const uint32_t *pram, uint32_t pram_words)
{
    if (!ctx || !ctx->enabled || !ctx->params_loaded || !pram || pram_words == 0u) {
        return false;
    }
    uint64_t h = dsp56_fnv1a_pram(pram, pram_words);
    ctx->gp_cached_hash = h;
    ctx->gp_hash_matched = (h == ctx->params.gp_pram_fnv1a);
    return ctx->gp_hash_matched;
}

bool dsp_native_ep_matches(DspNativeCtx *ctx, const uint32_t *pram, uint32_t pram_words)
{
    if (!ctx || !ctx->enabled || !ctx->params_loaded || !ctx->params.ep.valid ||
        !pram || pram_words == 0u) {
        return false;
    }
    const DspEpParams *ep = &ctx->params.ep;
    uint64_t h = fnv1a_pram_ranges(pram, pram_words, ep->hash_ranges, ep->hash_range_count);
    ctx->ep_cached_hash = h;
    ctx->ep_hash_matched = (h == ctx->params.ep_pram_fnv1a);
    return ctx->ep_hash_matched;
}

/* Run one SuperExec DMA descriptor (or chain) from X memory, as the DSP does. */
static bool gp_run_simple_dma(DspMemView *mem, uint32_t desc)
{
    return dsp_dma_run_chain(mem, desc, 64u);
}

/* The SuperExec's per-frame doorbell service, done natively. Each frame,
 * before it calls the effects, the SuperExec:
 *   1. DMAs the command block (hdr_words words at scratch hdr_scratch_off)
 *      into X:hdr_xram_base;
 *   2. if the command word is 0, does nothing else;
 *   3. on the PRAM-load bit loads a new program: the interpreter runs that
 *      frame (it also clears the effects' X/Y memory);
 *   4. on the commit bit builds the commit DMA descriptor at X:dma_desc_xram
 *      (dst = dst_xram_base + block[dst_off_slot], src = block[src_scratch_slot],
 *      count = block[word_count_slot]) and runs it;
 *   5. for any non-zero command clears the command word and DMAs the whole
 *      command block back to scratch (the doorbell clear the CPU waits on).
 * Returns false when the interpreter must run this frame. */
bool dsp_native_service_gp_doorbell(const DspParamSet *ps, DspMemView *mem)
{
    if (!ps || !mem || !mem->scratch_rw) {
        return true;
    }
    const DspGpCommitParams *c = &ps->gp_commit;
    if (c->hdr_words == 0u || c->hdr_words > 16u ||
        c->hdr_xram_base + c->hdr_words > mem->xram_size) {
        return true;
    }

    uint8_t raw[16u * 4u];
    uint32_t hdr[16u];
    mem->scratch_rw(mem->scratch_opaque, raw, c->hdr_scratch_off, c->hdr_words * 4u, false);
    for (uint32_t i = 0u; i < c->hdr_words; i++) {
        hdr[i] = rd_le32_u8(raw + i * 4u) & DSP56_MASK24;
        dsp_mem_write_x(mem, c->hdr_xram_base + i, hdr[i]);
    }

    uint32_t cmd = hdr[c->cmd_slot];
    if (cmd == 0u) {
        return true;
    }

    /* PRAM reload must be handled by the interpreter. */
    if ((cmd & (1u << c->pram_load_bit)) != 0u) {
        return false;
    }

    if ((cmd & (1u << c->commit_bit)) != 0u) {
        uint32_t d = c->dma_desc_xram;
        if (d + 6u >= mem->xram_size) {
            return false;
        }
        dsp_mem_write_x(mem, d + 0u, 0x4000u | (d & 0x3FFFu));
        dsp_mem_write_x(mem, d + 1u, c->dma_desc_ctrl);
        dsp_mem_write_x(mem, d + 2u, hdr[c->word_count_slot]);
        dsp_mem_write_x(mem, d + 3u, (c->dst_xram_base + hdr[c->dst_off_slot]) & DSP56_MASK24);
        dsp_mem_write_x(mem, d + 4u, hdr[c->src_scratch_slot]);
        if (!gp_run_simple_dma(mem, d)) {
            return false;
        }
    }

    /* Clear the command word and write the whole block back, as the SuperExec does. */
    dsp_mem_write_x(mem, c->hdr_xram_base + c->cmd_slot, 0u);
    for (uint32_t i = 0u; i < c->hdr_words; i++) {
        uint32_t v = dsp_mem_read_x(mem, c->hdr_xram_base + i);
        raw[i * 4u + 0u] = (uint8_t)(v & 0xFFu);
        raw[i * 4u + 1u] = (uint8_t)((v >> 8) & 0xFFu);
        raw[i * 4u + 2u] = (uint8_t)((v >> 16) & 0xFFu);
        raw[i * 4u + 3u] = 0u;
    }
    mem->scratch_rw(mem->scratch_opaque, raw, c->hdr_scratch_off, c->hdr_words * 4u, true);
    return true;
}

/* The XRAM offset of a stage's flags word (bit 0 = initialised), by kind. */
static uint32_t gp_stage_flags_off(const DspGpStage *st)
{
    switch (st->kind) {
    case DSP_STAGE_SPLITTER:    return st->u.splitter.flags_off;
    case DSP_STAGE_DUAL_BIQUAD: return st->u.dual_biquad.flags_off;
    case DSP_STAGE_COMB_DELAY:  return st->u.comb_delay.flags_off;
    case DSP_STAGE_MIX2TO1:     return st->u.mix2to1.flags_off;
    case DSP_STAGE_FDN_REVERB:  return st->u.fdn_reverb.flags_xram_off;
    case DSP_STAGE_XTALK:       return st->u.xtalk.flags_xram_off;
    case DSP_STAGE_DECIMATOR:   return st->u.decimator.flags_off;
    default:                    return UINT32_MAX;
    }
}

/* Latch a native GP fault: this frame completes (its effects already ran, so it
 * cannot be handed to the interpreter without running them twice); from the next
 * frame on the interpreter runs for the rest of the session. One log line. */
static void gp_fault(DspNativeCtx *ctx, const char *what)
{
    if (!ctx->gp_fault) {
        ctx->gp_fault = true;
        fprintf(stderr, "[APU-NATIVE] native GP stopped (%s); the interpreter runs from here\n", what);
    }
}

static void gp_dma_output_ring(DspNativeCtx *ctx, const DspParamSet *ps, DspMemView *mem)
{
    if (!mem || !mem->scratch_rw || ps->gp_ring_stride_bytes == 0u) {
        return;
    }
    uint8_t chunk[DSP_NATIVE_FRAME_SAMPLES * 4u];
    uint32_t sub_off = (ctx->gp_ring_subframe & 15u) * DSP_NATIVE_FRAME_SAMPLES * 4u;

    for (uint32_t ch = 0u; ch < DSP_PARAMS_RING_CHANS; ch++) {
        uint32_t bin = ps->gp_ring_mixbins[ch];
        uint32_t base_x = 0x1400u + bin * DSP_NATIVE_FRAME_SAMPLES;
        for (uint32_t i = 0u; i < DSP_NATIVE_FRAME_SAMPLES; i++) {
            uint32_t w = dsp_mem_read_x(mem, base_x + i) << 8;
            chunk[i * 4u + 0u] = (uint8_t)(w & 0xFFu);
            chunk[i * 4u + 1u] = (uint8_t)((w >> 8) & 0xFFu);
            chunk[i * 4u + 2u] = (uint8_t)((w >> 16) & 0xFFu);
            chunk[i * 4u + 3u] = (uint8_t)((w >> 24) & 0xFFu);
        }
        uint32_t dst = ps->gp_ring_base_addr + ch * ps->gp_ring_stride_bytes + sub_off;
        mem->scratch_rw(mem->scratch_opaque, chunk, dst, sizeof(chunk), true);
    }
    ctx->gp_ring_subframe = (ctx->gp_ring_subframe + 1u) & 15u;
}

bool dsp_native_run_gp_frame(DspNativeCtx *ctx,
                             const uint32_t *pram, uint32_t pram_words,
                             DspMemView *mem)
{
    if (!ctx || !mem || !ctx->enabled || !ctx->params_loaded) {
        return false;
    }
    if (!ctx->gp_hash_matched) {
        if (!dsp_native_gp_matches(ctx, pram, pram_words)) {
            return false;
        }
    }

    if (ctx->gp_fault) {
        return false;
    }

    const DspParamSet *ps = &ctx->params;
    if (!dsp_native_service_gp_doorbell(ps, mem)) {
        /* A program load (or a command form not handled natively): the
         * interpreter runs this frame. A program load also clears the effects'
         * X/Y memory, so the native filter state restarts from zero too. */
        dsp_native_reset_gp(ctx);
        return false;
    }

    /* An effect whose "initialised" flag (bit 0 of its flags word) is clear runs
     * its one-time init this frame. The interpreter runs such a frame, so the init
     * is the program's own; native continues next frame from the same memory
     * (every native block keeps its state in DSP memory). The doorbell service
     * above leaves the command block consumed, so the interpreted frame sees no
     * command, exactly as after the SuperExec's own service. */
    for (uint32_t i = 0u; i < ps->gp_num_stages; i++) {
        uint32_t fo = gp_stage_flags_off(&ps->stages[i]);
        if (fo != UINT32_MAX &&
            (dsp_mem_read_x(mem, ps->stages[i].xram_base + fo) & 1u) == 0u) {
            return false;
        }
    }

    for (uint32_t i = 0u; i < ps->gp_num_stages; i++) {
        const DspGpStage *st = &ps->stages[i];
        switch (st->kind) {
        case DSP_STAGE_SPLITTER:
            dsp_block_splitter(mem, st, DSP_NATIVE_FRAME_SAMPLES);
            break;
        case DSP_STAGE_DUAL_BIQUAD:
            dsp_block_dual_biquad(mem, st, &ctx->biquad_state[i], DSP_NATIVE_FRAME_SAMPLES);
            break;
        case DSP_STAGE_COMB_DELAY:
            dsp_block_comb_delay(mem, st, &ctx->comb_state[i], DSP_NATIVE_FRAME_SAMPLES);
            break;
        case DSP_STAGE_MIX2TO1:
            dsp_block_mix2to1(mem, st, DSP_NATIVE_FRAME_SAMPLES);
            break;
        case DSP_STAGE_FDN_REVERB:
            dsp_block_fdn_reverb(mem, st, ps, &ctx->reverb_state[i], DSP_NATIVE_FRAME_SAMPLES);
            if (ctx->reverb_state[i].fault) {
                gp_fault(ctx, "reverb memory");
            }
            break;
        case DSP_STAGE_XTALK:
            dsp_block_xtalk(mem, st, &ctx->xtalk_state[i], DSP_NATIVE_FRAME_SAMPLES);
            break;
        case DSP_STAGE_DECIMATOR:
            dsp_block_decimator(mem, st, &ctx->decim_state[i], DSP_NATIVE_FRAME_SAMPLES);
            if (ctx->decim_state[i].fault) {
                gp_fault(ctx, "decimator output DMA");
            }
            break;
        default:
            return false;
        }
    }

    /* The SuperExec's first per-frame DMA after the effects: the GP->EP output
     * ring, a circular chain whose descriptors keep their ring offsets in X
     * memory, run from X memory exactly as the DSP DMA engine does (so the ring
     * position is the interpreter's, also across an interpreter<->native switch). */
    if (ps->gp_commit.ring_dma_desc_xram != 0u) {
        if (!gp_run_simple_dma(mem, ps->gp_commit.ring_dma_desc_xram)) {
            gp_fault(ctx, "output ring DMA");
        }
    } else {
        gp_dma_output_ring(ctx, ps, mem);
    }
    /* The SuperExec's second per-frame DMA after the effects (a block of
     * mixbins copied to scratch), run from the descriptor in X memory. */
    if (ps->gp_commit.post_dma_desc_xram != 0u) {
        (void)gp_run_simple_dma(mem, ps->gp_commit.post_dma_desc_xram);
    }
    return true;
}

bool dsp_native_run_ep_frame(DspNativeCtx *ctx,
                             uint32_t *pram, uint32_t pram_words,
                             DspMemView *mem,
                             dsp_fifo_write_fn fifo_write,
                             dsp_ep_snoop_fn snoop_cb,
                             void *cb_opaque)
{
    if (!ctx || !mem || !pram || !ctx->enabled || !ctx->params_loaded || !ctx->params.ep.valid) {
        return false;
    }
    if (!ctx->ep_hash_matched) {
        if (!dsp_native_ep_matches(ctx, pram, pram_words)) {
            ctx->ep_decline = 1u;
            return false;
        }
    }

    const DspEpParams *ep = &ctx->params.ep;
    uint32_t pl_on  = dsp_mem_read_x(mem, ep->config_xram_base + ep->config_pl_idx);
    uint32_t ac3_on = dsp_mem_read_x(mem, ep->config_xram_base + ep->config_ac3_idx);
    uint32_t mode   = dsp_mem_read_x(mem, ep->config_xram_base + ep->config_mode_idx);

    /* Only handle Stereo (mode==2) and Mono (mode==1) when PL/AC-3 are off.
     * Fall back to the interpreter for boot frames (mode==0), Pro Logic, or AC-3. */
    if (pl_on != 0u || ac3_on != 0u || (mode != 1u && mode != 2u)) {
        ctx->ep_decline = 2u;
        return false;
    }

    if (!mem->scratch_rw || ep->ring_toc_pram_addr >= pram_words ||
        ep->pingpong_pram_addr >= pram_words) {
        ctx->ep_decline = 3u;
        return false;
    }
    ctx->ep_decline = 0u;

    uint32_t ring_base_words = pram[ep->ring_toc_pram_addr] & DSP56_MASK24;
    uint32_t pp_word_off = pram[ep->pingpong_pram_addr] & DSP56_MASK24;
    uint32_t ch_buf[DSP_PARAMS_EP_CHANS][DSP_EP_BLOCK_SAMPLES];
    uint8_t raw[DSP_EP_BLOCK_SAMPLES * 4u];

    /* Ring word format. The interpreter's GP and the SuperExec's own ring DMA
     * chain (ring_dma_desc_xram, NDSP v7) write each 24-bit sample right-
     * justified in a 32-bit word, and the EP's DMA reads it back as
     * word & 0xFFFFFF. Only the old C ring writer (gp_dma_output_ring, used when
     * there is no ring chain) stores samples shifted left by 8. Reading a
     * right-justified ring with >> 8 dropped the signal to 1/256 and turned
     * every negative sample into a positive offset: a constant loud rumble
     * instead of the game's sound (owner report 2026-11-30). */
    bool ring_left_justified = ctx->params.gp_commit.ring_dma_desc_xram == 0u &&
                               ctx->params.gp_ring_stride_bytes != 0u &&
                               !ctx->gp_fault;
    for (uint32_t ch = 0u; ch < DSP_PARAMS_EP_CHANS; ch++) {
        uint32_t byte_addr = (ring_base_words + (ch << 9) + pp_word_off) * 4u;
        mem->scratch_rw(mem->scratch_opaque, raw, byte_addr, sizeof(raw), false);
        for (uint32_t i = 0u; i < DSP_EP_BLOCK_SAMPLES; i++) {
            uint32_t v = rd_le32_u8(raw + i * 4u);
            ch_buf[ch][i] = (ring_left_justified ? (v >> 8) : v) & DSP56_MASK24;
        }
    }

    /* Toggle ping-pong offset (bit 8: 0 <-> 0x100) and advance EP frame counter. */
    pram[ep->pingpong_pram_addr] = (pp_word_off ^ 0x100u) & DSP56_MASK24;
    if (ep->frame_counter_pram_addr != 0u && ep->frame_counter_pram_addr < pram_words) {
        pram[ep->frame_counter_pram_addr] = (pram[ep->frame_counter_pram_addr] + 1u) & DSP56_MASK24;
    }

    bool apply_pre = dsp_mem_read_x(mem, ep->config_xram_base + ep->config_prescale_idx) != 0u;
    uint32_t pre_gain = dsp_mem_read_x(mem, ep->config_xram_base + ep->config_prescale_gain_idx);

    const uint32_t *ptrs[DSP_PARAMS_EP_CHANS];
    for (uint32_t ch = 0u; ch < DSP_PARAMS_EP_CHANS; ch++) {
        ptrs[ch] = ch_buf[ch];
    }

    uint32_t out_l[DSP_EP_BLOCK_SAMPLES];
    uint32_t out_r[DSP_EP_BLOCK_SAMPLES];
    if (mode == 2u) {
        dsp_block_ep_stereo(ep, ptrs, out_l, out_r, apply_pre, pre_gain);
    } else {
        dsp_block_ep_mono(ep, ptrs, out_l, out_r, apply_pre, pre_gain);
    }

    DspEpMeterOut meter;
    dsp_block_ep_peak_rms(out_l, out_r, &meter);
    if (ep->peak_rms_pram_base + 3u < pram_words) {
        pram[ep->peak_rms_pram_base + 0u] = meter.peak_l & DSP56_MASK24;
        pram[ep->peak_rms_pram_base + 1u] = meter.peak_r & DSP56_MASK24;
        pram[ep->peak_rms_pram_base + 2u] = meter.rms_l & DSP56_MASK24;
        pram[ep->peak_rms_pram_base + 3u] = meter.rms_r & DSP56_MASK24;
    }

    /* Write outputs to EP XRAM and interleave for FIFO 0 + headroom snoop. */
    uint32_t snoop[DSP_EP_BLOCK_SAMPLES * 2u];
    uint8_t fifo_bytes[DSP_EP_BLOCK_SAMPLES * 2u * 2u];
    for (uint32_t i = 0u; i < DSP_EP_BLOCK_SAMPLES; i++) {
        dsp_mem_write_x(mem, ep->out_xram_l + i, out_l[i]);
        dsp_mem_write_x(mem, ep->out_xram_r + i, out_r[i]);
        snoop[i * 2u + 0u] = out_l[i] & DSP56_MASK24;
        snoop[i * 2u + 1u] = out_r[i] & DSP56_MASK24;
        uint16_t l16 = (uint16_t)(out_l[i] >> 8);
        uint16_t r16 = (uint16_t)(out_r[i] >> 8);
        fifo_bytes[i * 4u + 0u] = (uint8_t)(l16 & 0xFFu);
        fifo_bytes[i * 4u + 1u] = (uint8_t)((l16 >> 8) & 0xFFu);
        fifo_bytes[i * 4u + 2u] = (uint8_t)(r16 & 0xFFu);
        fifo_bytes[i * 4u + 3u] = (uint8_t)((r16 >> 8) & 0xFFu);
    }

    if (snoop_cb) {
        snoop_cb(cb_opaque, snoop);
    }
    if (fifo_write) {
        fifo_write(cb_opaque, fifo_bytes, 0u, sizeof(fifo_bytes));
    }
    return true;
}
