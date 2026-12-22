/*
 * Unit tests for portable native DSP56300 arithmetic, parameter loader,
 * generic GP/EP building blocks, SuperExec doorbell commits, live XRAM
 * parameter updates, and immutable-range EP PRAM hash matching.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "apu/native/dsp56k_arith.h"
#include "apu/native/dsp_params.h"
#include "apu/native/dsp_blocks.h"
#include "apu/native/dsp_reverb.h"
#include "apu/native/dsp_ep_mix.h"
#include "apu/native/dsp_native.h"

static int g_failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

typedef struct TestScratch {
    uint8_t buf[0x4000];
} TestScratch;

static void test_scratch_rw(void *opaque, uint8_t *ptr, uint32_t addr, size_t len, bool write)
{
    TestScratch *ts = (TestScratch *)opaque;
    if (!ts || (uint64_t)addr + len > sizeof(ts->buf)) {
        if (!write) {
            memset(ptr, 0, len);
        }
        return;
    }
    if (write) {
        memcpy(ts->buf + addr, ptr, len);
    } else {
        memcpy(ptr, ts->buf + addr, len);
    }
}

static void store_u32_le(uint8_t *dst, uint32_t val)
{
    for (unsigned b = 0u; b < 4u; b++) {
        dst[b] = (uint8_t)((val >> (b * 8u)) & 0xFFu);
    }
}

static uint32_t load_u32_le(const uint8_t *src)
{
    uint32_t val = 0u;
    for (unsigned b = 0u; b < 4u; b++) {
        val |= ((uint32_t)src[b]) << (b * 8u);
    }
    return val;
}

static void test_arith(void)
{
    /* Sign extension & masking */
    CHECK(dsp56_sext24(0x7FFFFFu) == 8388607, "sext24 max pos");
    CHECK(dsp56_sext24(0x800000u) == -8388608, "sext24 max neg");
    CHECK(dsp56_sext24(0xFFFFFFu) == -1, "sext24 -1");
    CHECK(dsp56_mask24(-1) == 0xFFFFFFu, "mask24 -1");

    /* Fractional multiply: 0.5 * 0.5 = 0.25 -> 0x400000 * 0x400000 -> 0x200000 in A1 */
    dsp56_acc_t p = dsp56_mul(0x400000u, 0x400000u, false);
    CHECK(dsp56_read24(p, DSP56_SCALE_NONE) == 0x200000u, "0.5 * 0.5 == 0.25");

    /* Negated multiply */
    dsp56_acc_t pn = dsp56_mul(0x400000u, 0x400000u, true);
    CHECK(dsp56_read24(pn, DSP56_SCALE_NONE) == 0xE00000u, "-(0.5 * 0.5) == -0.25");

    /* Convergent round-to-even (0.5 LSB ties to even) */
    dsp56_acc_t tie_even = dsp56_from_parts(0x00u, 0x000002u, 0x800000u);
    CHECK(dsp56_read24(dsp56_rnd(tie_even, DSP56_SCALE_NONE), DSP56_SCALE_NONE) == 0x000002u,
          "rnd tie to even (2.5 -> 2)");
    dsp56_acc_t tie_odd = dsp56_from_parts(0x00u, 0x000003u, 0x800000u);
    CHECK(dsp56_read24(dsp56_rnd(tie_odd, DSP56_SCALE_NONE), DSP56_SCALE_NONE) == 0x000004u,
          "rnd tie to even (3.5 -> 4)");

    /* Saturation on read24 */
    dsp56_acc_t over_pos = dsp56_add(dsp56_from_w24(0x600000u), dsp56_from_w24(0x600000u));
    CHECK(dsp56_read24(over_pos, DSP56_SCALE_NONE) == 0x7FFFFFu, "positive saturation");
    dsp56_acc_t over_neg = dsp56_add(dsp56_from_w24(0x900000u), dsp56_from_w24(0x900000u));
    CHECK(dsp56_read24(over_neg, DSP56_SCALE_NONE) == 0x800000u, "negative saturation");

    /* S1=1 scaling up (<< 1) */
    dsp56_acc_t half = dsp56_from_w24(0x200000u);
    CHECK(dsp56_read24(half, DSP56_SCALE_UP) == 0x400000u, "S1=1 scale up");

    /* Circular modulo addressing (m_reg=10 -> modulo 11, aligned block 0..10) */
    uint16_t r = 10u;
    r = dsp56_mod_advance(r, 1, 10u);
    CHECK(r == 0u, "modulo 11 wrap forward");
    r = dsp56_mod_advance(r, -1, 10u);
    CHECK(r == 10u, "modulo 11 wrap backward");
}

static void test_blocks_live_xram_and_ep(void)
{
    uint32_t xram[1024];
    uint32_t yram[512];
    uint32_t mixbuf[1024];
    memset(xram, 0, sizeof(xram));
    memset(yram, 0, sizeof(yram));
    memset(mixbuf, 0, sizeof(mixbuf));

    DspMemView mem = { xram, 1024u, yram, 512u, mixbuf, 1024u, NULL, NULL };

    /* Fill synthetic input at mixbin 0 (X:$1400) with 0x200000 (0.25) */
    for (uint32_t i = 0; i < DSP_NATIVE_FRAME_SAMPLES; i++) {
        dsp_mem_write_x(&mem, 0x1400u + i, 0x200000u);
    }

    /* Test splitter reading live gains from XRAM */
    DspGpStage sp_st;
    memset(&sp_st, 0, sizeof(sp_st));
    sp_st.kind = DSP_STAGE_SPLITTER;
    sp_st.xram_base = 0x0080u;
    sp_st.u.splitter.flags_off     = 4u;
    sp_st.u.splitter.in_addr_off   = 5u;
    sp_st.u.splitter.out_addrs_off = 6u;
    sp_st.u.splitter.num_outs_off  = 14u;
    sp_st.u.splitter.gains_off     = 15u;
    sp_st.u.splitter.mix_bit       = 1u;

    xram[0x0080u + 4u]  = 0u;       /* overwrite mode */
    xram[0x0080u + 5u]  = 0x1400u;  /* in_addr */
    xram[0x0080u + 6u]  = 0x0200u;  /* out0 */
    xram[0x0080u + 7u]  = 0x0220u;  /* out1 */
    xram[0x0080u + 14u] = 2u;       /* num_outs */
    xram[0x0080u + 15u] = 0x400000u; /* gain0 = 0.5 */
    xram[0x0080u + 16u] = 0x400000u; /* gain1 = 0.5 */

    dsp_block_splitter(&mem, &sp_st, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(dsp_mem_read_x(&mem, 0x0200u) == 0x100000u, "splitter out0 == 0.125");
    CHECK(dsp_mem_read_x(&mem, 0x0220u) == 0x100000u, "splitter out1 == 0.125");

    /* Live gain update in XRAM takes effect immediately */
    xram[0x0080u + 15u] = 0x200000u; /* gain0 = 0.25 */
    dsp_block_splitter(&mem, &sp_st, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(dsp_mem_read_x(&mem, 0x0200u) == 0x080000u, "splitter live gain update == 0.0625");

    /* Test mix2to1 reading live gains from XRAM */
    DspGpStage mx_st;
    memset(&mx_st, 0, sizeof(mx_st));
    mx_st.kind = DSP_STAGE_MIX2TO1;
    mx_st.xram_base = 0x0100u;
    mx_st.u.mix2to1.flags_off  = 4u;
    mx_st.u.mix2to1.in_a_off   = 5u;
    mx_st.u.mix2to1.in_b_off   = 6u;
    mx_st.u.mix2to1.out_off    = 7u;
    mx_st.u.mix2to1.gain_a_off = 8u;
    mx_st.u.mix2to1.gain_b_off = 9u;
    mx_st.u.mix2to1.mix_bit    = 1u;

    xram[0x0100u + 4u] = 0u;
    xram[0x0100u + 5u] = 0x0200u; /* 0.0625 */
    xram[0x0100u + 6u] = 0x0220u; /* 0.1250 */
    xram[0x0100u + 7u] = 0x0240u;
    xram[0x0100u + 8u] = 0x400000u; /* 0.5 */
    xram[0x0100u + 9u] = 0x400000u; /* 0.5 */
    dsp_block_mix2to1(&mem, &mx_st, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(dsp_mem_read_x(&mem, 0x0240u) == 0x0C0000u, "mix2to1 live == 0.09375");

    /* Test dual biquad reading live coefficients & mid_gain from XRAM */
    DspGpStage bq_st;
    DspDualBiquadState bq_state;
    memset(&bq_st, 0, sizeof(bq_st));
    memset(&bq_state, 0, sizeof(bq_state));
    bq_st.kind = DSP_STAGE_DUAL_BIQUAD;
    bq_st.xram_base = 0x0140u;
    bq_st.u.dual_biquad.flags_off     = 4u;
    bq_st.u.dual_biquad.in_addr_off   = 5u;
    bq_st.u.dual_biquad.out_addr_off  = 6u;
    bq_st.u.dual_biquad.mid_gain_off  = 7u;
    bq_st.u.dual_biquad.bq1_off       = 8u;
    bq_st.u.dual_biquad.bq2_off       = 13u;
    bq_st.u.dual_biquad.mid_gain_init = 0x400000u;
    bq_st.u.dual_biquad.pre_shift     = 0u;
    bq_st.u.dual_biquad.stage1_scale  = DSP56_SCALE_NONE;
    bq_st.u.dual_biquad.stage2_scale  = DSP56_SCALE_NONE;
    bq_st.u.dual_biquad.out_scale     = DSP56_SCALE_NONE;
    bq_st.u.dual_biquad.mix_bit       = 1u;

    xram[0x0140u + 4u] = 0u;
    xram[0x0140u + 5u] = 0x1400u; /* 0.25 */
    xram[0x0140u + 6u] = 0x0260u;
    xram[0x0140u + 8u] = 0x400000u; /* bq1.b0 = 0.5 */
    xram[0x0140u + 13u] = 0x400000u; /* bq2.b0 = 0.5 */
    dsp_block_dual_biquad(&mem, &bq_st, &bq_state, DSP_NATIVE_FRAME_SAMPLES);
    /* 0.25 * 0.5 (bq1) * 0.5 (mid_gain_init) * 0.5 (bq2) = 0.03125 (0x040000) */
    CHECK(dsp_mem_read_x(&mem, 0x0260u) == 0x040000u, "dual_biquad init mid_gain & bq coeffs");

    /* Mutate bq1.b0 and mid_gain in live XRAM (simulating CommitEffectData) */
    xram[0x0140u + 7u] = 0x200000u; /* mid_gain = 0.25 */
    xram[0x0140u + 8u] = 0x200000u; /* bq1.b0 = 0.25 */
    dsp_block_dual_biquad(&mem, &bq_st, &bq_state, DSP_NATIVE_FRAME_SAMPLES);
    /* 0.25 * 0.25 * 0.25 * 0.5 = 0.0078125 (0x010000) */
    CHECK(dsp_mem_read_x(&mem, 0x0260u) == 0x010000u, "dual_biquad live XRAM coeff update");

    /* Test decimator respects live XRAM gain == 0 (mute) without fallback */
    DspGpStage dc_st;
    DspDecimState dc_state;
    memset(&dc_st, 0, sizeof(dc_st));
    memset(&dc_state, 0, sizeof(dc_state));
    dc_st.kind = DSP_STAGE_DECIMATOR;
    dc_st.xram_base = 0x0180u;
    dc_st.u.decimator.flags_off      = 4u;
    dc_st.u.decimator.in_addr_off    = 5u;
    dc_st.u.decimator.out_addr_off   = 6u;
    dc_st.u.decimator.ratio_off      = 7u;
    dc_st.u.decimator.gain_xram_off  = 8u;
    dc_st.u.decimator.phase_off      = 16u;
    dc_st.u.decimator.post_mul_count = 0u;
    dc_st.u.decimator.ring_bytes     = 0u;
    xram[0x0180u + 5u] = 0x1400u;
    xram[0x0180u + 6u] = 0x0280u;
    xram[0x0180u + 7u] = 1u;
    xram[0x0180u + 8u] = 0u; /* committed mute */
    xram[0x0280u] = 0x123456u;
    dsp_block_decimator(&mem, &dc_st, &dc_state, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(dsp_mem_read_x(&mem, 0x0280u) == 0u, "decimator honours live zero gain");

    /* Test EP stereo downmix + Peak/RMS */
    DspEpParams ep;
    memset(&ep, 0, sizeof(ep));
    ep.valid = 1u;
    ep.stereo_l_coeffs[0] = 0x7FFFFFu; /* L */
    ep.stereo_l_coeffs[1] = 0x400000u; /* 0.5*C */
    ep.stereo_r_coeffs[2] = 0x7FFFFFu; /* R */
    ep.stereo_r_coeffs[1] = 0x400000u; /* 0.5*C */

    uint32_t ch[5][DSP_EP_BLOCK_SAMPLES];
    memset(ch, 0, sizeof(ch));
    for (uint32_t i = 0; i < DSP_EP_BLOCK_SAMPLES; i++) {
        ch[0][i] = 0x200000u; /* L = 0.25 */
        ch[1][i] = 0x200000u; /* C = 0.25 */
        ch[2][i] = 0x100000u; /* R = 0.125 */
    }
    const uint32_t *ptrs[5] = { ch[0], ch[1], ch[2], ch[3], ch[4] };
    uint32_t out_l[DSP_EP_BLOCK_SAMPLES], out_r[DSP_EP_BLOCK_SAMPLES];
    dsp_block_ep_stereo(&ep, ptrs, out_l, out_r, false, 0u);
    CHECK(out_l[0] == 0x300000u, "EP stereo L == 0.375");
    CHECK(out_r[0] == 0x200000u, "EP stereo R == 0.250");

    DspEpMeterOut meter;
    dsp_block_ep_peak_rms(out_l, out_r, &meter);
    CHECK(meter.peak_l == 0x300000u, "EP meter peak_l");
    CHECK(meter.peak_r == 0x200000u, "EP meter peak_r");
    CHECK(meter.rms_l == DSP56_MAX24, "EP meter rms_l matches interpreter IFcc behavior");
    CHECK(meter.rms_r == DSP56_MAX24, "EP meter rms_r matches interpreter IFcc behavior");
}

static void test_superexec_doorbell_commit(void)
{
    DspParamSet ps;
    memset(&ps, 0, sizeof(ps));
    ps.gp_commit.hdr_scratch_off  = 0x0800u;
    ps.gp_commit.hdr_xram_base    = 0x0000u;
    ps.gp_commit.hdr_words        = 6u;
    ps.gp_commit.cmd_slot         = 4u;
    ps.gp_commit.pram_load_bit    = 0u;
    ps.gp_commit.commit_bit       = 1u;
    ps.gp_commit.dst_xram_base    = 0x0080u;
    ps.gp_commit.dst_off_slot     = 0u;
    ps.gp_commit.src_scratch_slot = 2u;
    ps.gp_commit.word_count_slot  = 3u;
    ps.gp_commit.dma_desc_xram    = 0x000Cu;
    ps.gp_commit.dma_desc_ctrl    = 0x59E0u;

    uint32_t xram[1024];
    uint32_t yram[64];
    uint32_t mixbuf[64];
    TestScratch ts;
    memset(xram, 0, sizeof(xram));
    memset(yram, 0, sizeof(yram));
    memset(mixbuf, 0, sizeof(mixbuf));
    memset(&ts, 0, sizeof(ts));

    DspMemView mem = { xram, 1024u, yram, 64u, mixbuf, 64u, test_scratch_rw, &ts };

    /* Stage 4 words at scratch 0x1000, commit to XRAM 0x0080 + 0x015A = 0x01DA */
    store_u32_le(ts.buf + 0x1000u + 0u,  0x00112233u);
    store_u32_le(ts.buf + 0x1000u + 4u,  0xFF445566u); /* upper byte masked to 24-bit */
    store_u32_le(ts.buf + 0x1000u + 8u,  0x00778899u);
    store_u32_le(ts.buf + 0x1000u + 12u, 0x00AABBCCu);

    store_u32_le(ts.buf + 0x0800u, 0x015Au); /* dst offset relative to 0x0080 */
    store_u32_le(ts.buf + 0x0808u, 0x1000u); /* src scratch byte offset */
    store_u32_le(ts.buf + 0x080Cu, 4u);      /* word count */
    store_u32_le(ts.buf + 0x0810u, 2u);      /* cmd = bit 1 (commit) */

    CHECK(dsp_native_service_gp_doorbell(&ps, &mem), "doorbell commit handled natively");
    CHECK(xram[0x01DAu] == 0x112233u, "committed word 0");
    CHECK(xram[0x01DBu] == 0x445566u, "committed word 1 (24-bit masked)");
    CHECK(xram[0x01DCu] == 0x778899u, "committed word 2");
    CHECK(xram[0x01DDu] == 0xAABBCCu, "committed word 3");
    CHECK(load_u32_le(ts.buf + 0x0810u) == 0u, "scratch doorbell cleared");
    CHECK(xram[0x0004u] == 0u, "xram doorbell cleared");
    CHECK(xram[0x000Eu] == 4u && xram[0x000Fu] == 0x01DAu && xram[0x0010u] == 0x1000u,
          "SuperExec commit DMA descriptor updated");

    /* PRAM reload command (bit 0) must return false for interpreter fallback */
    store_u32_le(ts.buf + 0x0810u, 3u);
    CHECK(!dsp_native_service_gp_doorbell(&ps, &mem), "PRAM reload falls back to interpreter");
}

static void test_hash_fallback_and_ep_ranges(void)
{
    DspNativeCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.enabled = true;
    ctx.params_loaded = true;
    ctx.params.magic = DSP_PARAMS_MAGIC;
    ctx.params.version = DSP_PARAMS_VERSION;
    ctx.params.gp_pram_fnv1a = 0x123456789ABCDEF0ull;
    ctx.params.ep.valid = 1u;
    ctx.params.ep.hash_range_count = 2u;
    ctx.params.ep.hash_ranges[0].start = 0u;
    ctx.params.ep.hash_ranges[0].count = 7u;
    ctx.params.ep.hash_ranges[1].start = 8u;
    ctx.params.ep.hash_ranges[1].count = 16u;

    uint32_t fake_pram[64];
    memset(fake_pram, 0, sizeof(fake_pram));
    for (uint32_t i = 0; i < 64u; i++) {
        fake_pram[i] = 0x1000u + i;
    }

    CHECK(!dsp_native_gp_matches(&ctx, fake_pram, 64u), "GP unknown hash rejected");
    CHECK(!dsp_native_ep_matches(&ctx, fake_pram, 64u), "EP unknown hash rejected");

    /* Compute expected EP immutable-range hash */
    uint64_t eh = 1469598103934665603ULL;
    for (uint32_t i = 0; i < 7u; i++) eh = (eh ^ fake_pram[i]) * 1099511628211ULL;
    for (uint32_t i = 8; i < 24u; i++) eh = (eh ^ fake_pram[i]) * 1099511628211ULL;
    ctx.params.ep_pram_fnv1a = eh;

    CHECK(dsp_native_ep_matches(&ctx, fake_pram, 64u), "EP immutable ranges match");

    /* Mutating frame counter at word 7 or overlay at word 40 must still match */
    fake_pram[7] = 0x00ABCDu;
    fake_pram[40] = 0x777777u;
    CHECK(dsp_native_ep_matches(&ctx, fake_pram, 64u), "EP matches across mutable PRAM changes");

    /* Mutating an immutable code word must reject */
    fake_pram[10] ^= 1u;
    CHECK(!dsp_native_ep_matches(&ctx, fake_pram, 64u), "EP rejects immutable code change");

    /* GP matching hash accepted, disabled context rejected */
    uint64_t h = dsp56_fnv1a_pram(fake_pram, 64u);
    ctx.params.gp_pram_fnv1a = h;
    CHECK(dsp_native_gp_matches(&ctx, fake_pram, 64u), "GP matching hash accepted");
    ctx.enabled = false;
    CHECK(!dsp_native_gp_matches(&ctx, fake_pram, 64u), "Disabled context always falls back");
}

/* The reverb never reads or writes outside DSP memory and never spins on a
 * corrupt descriptor: it latches a fault instead (native GP then stops). */
static void test_reverb_memory_safety(void)
{
    static uint32_t xram[1024];
    static uint32_t yram[512];
    static uint32_t mixbuf[1024];
    TestScratch ts;
    memset(xram, 0, sizeof(xram));
    memset(yram, 0, sizeof(yram));
    memset(mixbuf, 0, sizeof(mixbuf));
    memset(&ts, 0, sizeof(ts));
    DspMemView mem = { xram, 1024u, yram, 512u, mixbuf, 1024u, test_scratch_rw, &ts };

    DspGpStage st;
    memset(&st, 0, sizeof(st));
    st.kind = DSP_STAGE_FDN_REVERB;
    DspFdnReverbParams *p = &st.u.fdn_reverb;
    p->work_buf_count  = 1u;
    p->work_buf_stride = 32u;
    p->desc_stride     = 8u;
    p->flags_xram_off  = 0u;
    p->ramp_trigger_bit = 1u;
    p->rd_desc_off     = 8u;  /* one empty DMA node (set below) */
    p->wr_desc_off     = 8u;
    p->work_buf_off    = 2u;
    p->in_ptr_off      = 3u;
    p->dyn1_count      = 1u;
    p->dyn1_tbl_off    = 4u;
    p->dyn1_wr_off     = 16u;
    p->dyn1_rd_off     = 24u;
    p->ramp_step_off   = 41u;
    p->xfade_mask_off  = 40u;
    p->xfade_phase_off = 42u;
    p->xfade_step_off  = 43u;
    p->xfade_gain_off  = 44u;
    p->xfade_rd_off    = 45u;
    p->xfade_wr_off    = 46u;
    p->xfade_wr_inc_off = 47u;
    p->xfade_tbl_off   = 48u;
    p->input_lpf_off   = 50u;  /* z, a1, b0 */
    p->elliptic_xram_off = 54u;

    /* 1: a layout that runs past the end of X memory. */
    DspFdnReverbState rs;
    dsp_reverb_reset(&rs);
    st.xram_base = 1020u;
    dsp_block_fdn_reverb(&mem, &st, NULL, &rs, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(rs.fault, "reverb layout past X memory latches a fault");

    /* 2: a ring descriptor whose size word is -1 (ring of 0 words) with a
     * negative tap position: the program would spin forever; native faults. */
    dsp_reverb_reset(&rs);
    st.xram_base = 0x100u;
    uint32_t *b = &xram[0x100u];
    b[0] = 1u | 2u;          /* initialised + parameter trigger */
    b[2] = 0x0200u;          /* work buffer in X */
    b[3] = 0x0240u;          /* input buffer in X */
    b[4] = 5u;               /* dyn1 delay */
    b[16 + 4] = 0u;          /* write position */
    b[16 + 6] = 0xFFFFFFu;   /* ring size - 1 = -1 */
    /* one empty linear DMA node (24-in-32 items, buffer 0xF, 0 words), then end */
    b[8 + 0] = 0x4000u;
    b[8 + 1] = (2u << 10) | (0xFu << 5);
    b[8 + 2] = 0u;
    b[8 + 3] = 0x0300u;
    dsp_block_fdn_reverb(&mem, &st, NULL, &rs, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(rs.fault, "corrupt reverb ring descriptor latches a fault (no hang)");

    /* 3: an input pointer whose 32-word span crosses the end of X memory. */
    dsp_reverb_reset(&rs);
    b[0] = 1u;
    b[40] = 0u;              /* crossfade idle */
    b[41] = 0xFFFFFFu;       /* ramp idle */
    b[16 + 6] = 0x3Fu;
    b[3] = 1024u - 8u;
    uint32_t guard = xram[1023];
    dsp_block_fdn_reverb(&mem, &st, NULL, &rs, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(rs.fault, "reverb input span past X memory latches a fault");
    CHECK(xram[1023] == guard, "reverb input span fault leaves X memory alone");

    /* 4: the same stage with sane pointers runs without a fault. */
    dsp_reverb_reset(&rs);
    b[3] = 0x0240u;
    dsp_block_fdn_reverb(&mem, &st, NULL, &rs, DSP_NATIVE_FRAME_SAMPLES);
    CHECK(!rs.fault, "sane reverb stage runs without a fault");
}

/* The native EP frame reads the GP->EP scratch ring in the format it was
 * written in. With the SuperExec's ring DMA chain (NDSP v7) or the
 * interpreter's GP the samples are right-justified 24-bit words; only the old
 * C ring writer stores them << 8. Reading a right-justified ring with >> 8
 * turned the whole mix into a constant rumble (owner report 2026-11-30). */
static uint32_t ep_frame_left(uint32_t ring_word, uint32_t ring_dma_desc, uint32_t ring_stride, bool gp_fault)
{
    static DspNativeCtx ctx;
    static TestScratch ts;
    static uint32_t xram[1024], yram[64], mixbuf[64], pram[64];
    memset(&ctx, 0, sizeof(ctx));
    memset(&ts, 0, sizeof(ts));
    memset(xram, 0, sizeof(xram));
    memset(pram, 0, sizeof(pram));
    ctx.enabled = true;
    ctx.params_loaded = true;
    ctx.ep_hash_matched = true;
    ctx.gp_fault = gp_fault;
    ctx.params.gp_commit.ring_dma_desc_xram = ring_dma_desc;
    ctx.params.gp_ring_stride_bytes = ring_stride;
    DspEpParams *ep = &ctx.params.ep;
    ep->valid = 1u;
    ep->stereo_l_coeffs[0] = 0x7FFFFFu;
    ep->stereo_r_coeffs[2] = 0x7FFFFFu;
    ep->config_xram_base = 0x300u;
    ep->config_pl_idx = 0u;
    ep->config_ac3_idx = 1u;
    ep->config_mode_idx = 2u;
    ep->config_prescale_idx = 3u;
    ep->config_prescale_gain_idx = 4u;
    ep->ring_toc_pram_addr = 1u;
    ep->pingpong_pram_addr = 2u;
    ep->peak_rms_pram_base = 10u;
    ep->out_xram_l = 0x100u;
    ep->out_xram_r = 0x200u;
    xram[0x302u] = 2u; /* stereo */
    for (uint32_t i = 0u; i < DSP_EP_BLOCK_SAMPLES; i++) {
        store_u32_le(ts.buf + i * 4u, ring_word); /* channel 0 (L): ring base 0, ping-pong 0 */
    }
    DspMemView mem = { xram, 1024u, yram, 64u, mixbuf, 64u, test_scratch_rw, &ts };
    if (!dsp_native_run_ep_frame(&ctx, pram, 64u, &mem, NULL, NULL, NULL)) {
        return 0xDEADu;
    }
    return xram[0x100u];
}

static void test_ep_ring_word_format(void)
{
    /* -0.25 right-justified, as the ring DMA chain and the interpreter write it. */
    uint32_t l = ep_frame_left(0x00E00000u, 0x20u, 0x800u, false);
    CHECK(l == 0xE00000u || l == 0xE00001u, "EP reads a right-justified ring (DMA chain) at full level, sign kept");
    /* No ring chain, but the GP stopped: the interpreter wrote the ring. */
    l = ep_frame_left(0x00E00000u, 0u, 0x800u, true);
    CHECK(l == 0xE00000u || l == 0xE00001u, "EP reads the interpreter's right-justified ring after a GP fault");
    /* The old C ring writer stores samples << 8. */
    l = ep_frame_left(0xE0000000u, 0u, 0x800u, false);
    CHECK(l == 0xE00000u || l == 0xE00001u, "EP reads the C ring writer's left-justified ring");
}

int main(void)
{
    test_arith();
    test_reverb_memory_safety();
    test_blocks_live_xram_and_ep();
    test_superexec_doorbell_commit();
    test_hash_fallback_and_ep_ranges();
    test_ep_ring_word_format();
    if (g_failures == 0) {
        printf("dsp_native_test: all checks passed\n");
        return 0;
    }
    fprintf(stderr, "dsp_native_test: %d failure(s)\n", g_failures);
    return 1;
}
