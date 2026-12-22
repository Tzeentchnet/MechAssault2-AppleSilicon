/*
 * Generic parameterised 2:1-decimated 4x4 FDN reverb + ramp sequencer.
 *
 * Portable C99, exact DSP56300 fixed-point arithmetic via dsp56k_arith.h.
 * Zero program-specific constants: all coefficients, scales, ramp counts,
 * shifts, and memory layouts come from DspFdnReverbParams and live XRAM.
 */

#include "dsp_reverb.h"

#include <string.h>

void dsp_reverb_reset(DspFdnReverbState *state)
{
    if (state) {
        memset(state, 0, sizeof(*state));
    }
}

/* A pointer read from X memory, used for `span` consecutive words. The span must
 * lie wholly inside one mixbuffer window or inside X memory; otherwise the
 * accesses go to the state's sink and the fault latches (the caller stops
 * native GP after this frame). */
static uint32_t *rev_span(DspMemView *m, DspFdnReverbState *s, uint32_t addr, uint32_t span)
{
    addr &= 0xFFFFu;
    if (span <= DSP_REVERB_SINK_WORDS) {
        if (addr >= 0x1400u && addr + span <= 0x1400u + m->mixbuf_size) {
            return &m->mixbuf[addr - 0x1400u];
        }
        if (addr >= 0x0C00u && addr + span <= 0x0C00u + m->mixbuf_size) {
            return &m->mixbuf[addr - 0x0C00u];
        }
        if (addr + span <= m->xram_size) {
            return &m->xram[addr];
        }
    }
    s->fault = true;
    memset(s->sink, 0, sizeof(s->sink));
    return s->sink;
}

static bool rev_x_ok(const DspMemView *m, uint64_t addr, uint64_t words)
{
    return addr + words <= (uint64_t)m->xram_size;
}

/* Every X word the stage addresses from its own base (r5 + a layout offset from
 * the .ndsp) must lie inside X memory. Checked once per session (per reset). */
static bool rev_layout_ok(const DspMemView *m, uint32_t r5, const DspFdnReverbParams *p)
{
    const uint64_t sd = p->desc_stride;
    uint64_t end = 0u;
#define REV_EXT(off, words) do { uint64_t e_ = (uint64_t)(off) + (uint64_t)(words); \
                                 if (e_ > end) end = e_; } while (0)
#define REV_DESCS(off, n) REV_EXT((off), (uint64_t)(n) * sd + 7u)
    REV_EXT(p->flags_xram_off, 1u);
    REV_EXT(p->input_lpf_off, 3u);
    REV_EXT(p->scratch_base_off, 1u);
    REV_EXT(p->in_ptr_off, 1u);
    REV_EXT(p->out_ch_off, 1u);
    REV_EXT(p->work_buf_off, p->work_buf_count);
    REV_EXT(p->line_tbl_off, (uint64_t)p->line_tbl_count * 2u);
    REV_EXT(p->line_tbl_off, (uint64_t)p->wr_desc_count * 2u);
    REV_EXT(p->line_tbl_off, 2u);
    REV_EXT(p->line_tbl_off, 2u * ((uint64_t)p->rd_bind_pair_lines + p->rd_bind_tail_count));
    REV_EXT(p->elliptic_xram_off, 10u);
    REV_EXT(p->ramp_cur_off, p->ramp_count);
    REV_EXT(p->ramp_tgt_off, p->ramp_count);
    REV_EXT(p->ramp_step_off, 1u);
    REV_DESCS(p->wr_desc_off, p->wr_desc_count);
    REV_DESCS((uint64_t)p->wr_desc_off + (uint64_t)p->wr_desc_count * sd, p->rd_desc_count);
    REV_DESCS(p->rd_desc_off, p->rd_desc_count);
    REV_DESCS(p->rd_desc_off, (uint64_t)p->rd_bind_shared_count +
                              (uint64_t)p->rd_bind_pair_lines * p->rd_bind_pair_taps +
                              p->rd_bind_tail_count);
    REV_EXT(p->rd_dsp_ptr_off, (uint64_t)p->rd_desc_count * sd + 1u);
    uint64_t wr_runs = 0u;
    for (uint32_t k = 0u; k < p->wr_buf_run_count; k++) {
        REV_EXT(p->wr_buf_runs[k].xram_off, 1u);
        wr_runs += p->wr_buf_runs[k].count;
    }
    REV_EXT(p->wr_dsp_ptr_off, wr_runs * sd + 1u);
    REV_EXT(p->st_er0_tbl_off, p->st_er0_count);
    REV_DESCS(p->st_er0_wr_off, 1u);
    REV_DESCS(p->st_er0_rd_off, p->st_er0_count);
    REV_EXT(p->st_er1_tbl_off, p->st_er1_count);
    REV_EXT(p->st_er1_base_off, 1u);
    REV_DESCS(p->st_er1_wr_off, 1u);
    REV_DESCS(p->st_er1_rd_off, p->st_er1_count);
    REV_EXT(p->st_diff_tbl_off, p->st_diff_count);
    REV_DESCS(p->st_diff_wr_off, p->st_diff_count);
    REV_DESCS(p->st_diff_rd_off, p->st_diff_count);
    REV_EXT(p->st_stereo_delay_off, 1u);
    REV_DESCS(p->st_stereo_wr_off, p->st_stereo_count);
    REV_DESCS(p->st_stereo_rd_off, p->st_stereo_count);
    REV_EXT(p->dyn0_tbl_off, (uint64_t)p->dyn0_lines * p->dyn0_taps_per_line);
    REV_DESCS(p->dyn0_wr_off, p->dyn0_lines);
    REV_DESCS(p->dyn0_rd_off, (uint64_t)p->dyn0_lines * p->dyn0_taps_per_line);
    REV_EXT(p->dyn1_tbl_off, p->dyn1_count);
    REV_DESCS(p->dyn1_wr_off, p->dyn1_count);
    REV_DESCS(p->dyn1_rd_off, p->dyn1_count);
    REV_EXT(p->xfade_mask_off, 1u);
    REV_EXT(p->xfade_phase_off, 1u);
    REV_EXT(p->xfade_step_off, 1u);
    REV_EXT(p->xfade_gain_off, 1u);
    REV_EXT(p->xfade_rd_off, 1u);
    REV_EXT(p->xfade_wr_off, 1u);
    REV_EXT(p->xfade_wr_inc_off, 1u);
    REV_EXT(p->xfade_tbl_off, 1u);
    REV_EXT(p->xfade_er1_tmp_off, p->st_er1_count);
    REV_EXT(p->xfade_stereo_tmp_off, p->st_stereo_count);
    REV_EXT(p->mix_gain_y0_off, 1u);
    REV_EXT(p->mix_gain_y1_off, 1u);
    for (uint32_t k = 0u; k < p->op_count; k++) {
        const DspReverbOp *op = &p->ops[k];
        switch (op->kind) {
        case DSP_REV_OP_SCALE:
        case DSP_REV_OP_MACR_ACC:
            REV_EXT(op->param_off, 1u);
            break;
        case DSP_REV_OP_LPF1:
            REV_EXT(op->param_off, 3u);
            break;
        case DSP_REV_OP_FDN_MAT:
            /* weights[k] = base[param_off - ch + k] for ch, k < fdn_count */
            if (p->fdn_count == 0u || (uint64_t)op->param_off + 1u < p->fdn_count) {
                return false;
            }
            REV_EXT(op->param_off, p->fdn_count);
            break;
        default:
            break;
        }
    }
    for (uint32_t k = 0u; k < p->mix_pair_count; k++) {
        REV_EXT(p->mix_pairs[k].gain_off, 2u);
    }
    for (uint32_t k = 0u; k < p->out_route_count; k++) {
        REV_EXT(p->out_routes[k].out_ptr_off, 1u);
    }
#undef REV_DESCS
#undef REV_EXT
    return rev_x_ok(m, (uint64_t)r5, end);
}

/* The program's scratch delay-line DMA chains, run exactly as the DSP DMA engine
 * would (bounds-checked, capped). A chain the runner refuses latches the fault. */
static void rev_run_dma_chain(DspMemView *m, DspFdnReverbState *s, uint32_t head_addr)
{
    if (!dsp_dma_run_chain(m, head_addr, 256u)) {
        s->fault = true;
    }
}

static void vec16_scale(uint32_t *buf, uint32_t gain)
{
    for (uint32_t i = 0u; i < 16u; i++) {
        buf[i] = dsp56_read24(dsp56_mul(buf[i], gain, false), DSP56_SCALE_NONE);
    }
}

static void vec16_macr_acc(const uint32_t *src, uint32_t *dst, uint32_t gain)
{
    for (uint32_t i = 0u; i < 16u; i++) {
        dsp56_acc_t a = dsp56_mac(dsp56_from_w24(dst[i]), src[i], gain, false);
        dst[i] = dsp56_read24(dsp56_rnd(a, DSP56_SCALE_NONE), DSP56_SCALE_NONE);
    }
}

static void vec16_add_inplace(const uint32_t *src, uint32_t *dst)
{
    for (uint32_t i = 0u; i < 16u; i++) {
        dsp56_acc_t a = dsp56_add(dsp56_from_w24(dst[i]), dsp56_from_w24(src[i]));
        dst[i] = dsp56_read24(a, DSP56_SCALE_NONE);
    }
}

static void vec16_sum2(const uint32_t *s0, const uint32_t *s1, uint32_t *dst)
{
    for (uint32_t i = 0u; i < 16u; i++) {
        dsp56_acc_t a = dsp56_add(dsp56_from_w24(s1[i]), dsp56_from_w24(s0[i]));
        dst[i] = dsp56_read24(a, DSP56_SCALE_NONE);
    }
}

static void vec16_lpf1(uint32_t *buf, uint32_t *lpf_state)
{
    uint32_t z  = lpf_state[0];
    uint32_t a1 = lpf_state[1];
    uint32_t b0 = lpf_state[2];
    for (uint32_t i = 0u; i < 16u; i++) {
        dsp56_acc_t acc = dsp56_add(dsp56_mul(a1, z, false), dsp56_mul(b0, buf[i], false));
        z = dsp56_read24(acc, DSP56_SCALE_NONE);
        buf[i] = z;
    }
    lpf_state[0] = z;
}

static void rev_set_tap(DspMemView *m, DspFdnReverbState *s,
                        uint32_t wr_desc, uint32_t rd_desc, uint32_t delay)
{
    uint32_t *xram = m->xram;
    if (!rev_x_ok(m, wr_desc, 7u) || !rev_x_ok(m, rd_desc, 5u)) {
        s->fault = true;
        return;
    }
    dsp56_acc_t acc = dsp56_sub(dsp56_from_w24(xram[wr_desc + 4u]), dsp56_from_w24(delay));
    /* Clear lower 4 bits of MSP (16-byte DMA alignment). */
    acc &= 0x00FFFFFFF0FFFFFFull;
    dsp56_acc_t ring_sz = dsp56_add(dsp56_from_w24(xram[wr_desc + 6u]), dsp56_from_w24(1u));
    if (dsp56_sext56(acc) < 0 && dsp56_sext56(ring_sz) <= 0) {
        s->fault = true; /* the program itself would spin forever here */
        return;
    }
    /* A real ring wraps a negative tap position once or twice; the cap only
     * bounds a corrupt descriptor (a tiny ring against a huge delay). */
    uint32_t guard = 0u;
    while (dsp56_sext56(acc) < 0) {
        if (++guard > 0x10000u) {
            s->fault = true;
            return;
        }
        acc = dsp56_add(acc, ring_sz);
    }
    xram[rd_desc + 4u] = dsp56_read24(acc, DSP56_SCALE_NONE);
}

static void rev_set_tap_batch(DspMemView *m, DspFdnReverbState *s,
                              uint32_t wr_desc, uint32_t rd_desc,
                              uint32_t tbl_addr, uint32_t base_off,
                              uint32_t n, uint32_t desc_stride)
{
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t d = dsp56_read24(
            dsp56_add(dsp56_from_w24(m->xram[tbl_addr + i]), dsp56_from_w24(base_off)),
            DSP56_SCALE_NONE);
        rev_set_tap(m, s, wr_desc, rd_desc + i * desc_stride, d);
    }
}

static uint32_t rev_link_descs(uint32_t *xram, uint32_t start, uint32_t ctrl,
                               uint32_t n, uint32_t words, uint32_t stride)
{
    uint32_t prev = start;
    uint32_t cur = start;
    for (uint32_t i = 0u; i < n; i++) {
        xram[prev + 0u] = cur & DSP56_MASK24;
        xram[cur + 1u]  = ctrl & DSP56_MASK24;
        xram[cur + 2u]  = words & DSP56_MASK24;
        xram[cur + 4u]  = 0u;
        prev = cur;
        cur += stride;
    }
    xram[prev + 0u] = 0x4000u;
    return cur;
}

static void rev_init_buffers(uint32_t *xram, uint32_t r5, const DspFdnReverbParams *p)
{
    uint32_t *tbl = &xram[r5 + p->work_buf_off];
    uint32_t addr = tbl[0];
    for (uint32_t idx = 0u; idx < p->work_buf_count; idx++) {
        tbl[idx] = addr & DSP56_MASK24;
        addr = (addr + p->work_buf_stride) & DSP56_MASK24;
    }
}

static void rev_update_dyn_taps(DspMemView *m, DspFdnReverbState *s,
                                uint32_t r5, const DspFdnReverbParams *p)
{
    uint32_t *xram = m->xram;
    uint32_t stride = p->desc_stride;
    uint32_t rd_step = p->dyn0_taps_per_line * stride;
    for (uint32_t line = 0u; line < p->dyn0_lines; line++) {
        rev_set_tap_batch(m, s,
                          r5 + p->dyn0_wr_off + line * stride,
                          r5 + p->dyn0_rd_off + line * rd_step,
                          r5 + p->dyn0_tbl_off + line * p->dyn0_taps_per_line,
                          0u, p->dyn0_taps_per_line, stride);
    }
    for (uint32_t idx = 0u; idx < p->dyn1_count; idx++) {
        uint32_t delay = xram[r5 + p->dyn1_tbl_off + idx];
        rev_set_tap(m, s,
                    r5 + p->dyn1_wr_off + idx * stride,
                    r5 + p->dyn1_rd_off + idx * stride,
                    delay);
    }
}

static void rev_init_all(DspMemView *m, DspFdnReverbState *s,
                         uint32_t r5, const DspFdnReverbParams *p)
{
    uint32_t *xram = m->xram;
    uint32_t stride = p->desc_stride;
    uint32_t *base = &xram[r5];

    /* Partition circular scratch into contiguous delay lines. */
    uint32_t addr = base[p->scratch_base_off];
    base[p->line_tbl_off] = addr;
    for (uint32_t idx = 1u; idx < p->line_tbl_count; idx++) {
        uint32_t prev_mask = base[p->line_tbl_off + (idx - 1u) * 2u + 1u];
        addr = (addr + prev_mask + 1u) & DSP56_MASK24;
        base[p->line_tbl_off + idx * 2u] = addr;
    }

    for (uint32_t idx = 0u; idx < 10u; idx++) {
        base[p->elliptic_xram_off + idx] = p->elliptic_coeffs[idx] & DSP56_MASK24;
    }

    rev_init_buffers(xram, r5, p);

    for (uint32_t idx = 0u; idx < p->ramp_count; idx++) {
        base[p->ramp_cur_off + idx] = base[p->ramp_tgt_off + idx];
    }
    base[p->ramp_step_off]   = DSP56_MASK24;
    base[p->xfade_phase_off] = 0u;
    base[p->xfade_mask_off]  = 0u;

    uint32_t rd_start = rev_link_descs(xram, r5 + p->wr_desc_off, p->wr_desc_ctrl,
                                       p->wr_desc_count, p->desc_words, stride);
    rev_link_descs(xram, rd_start, p->rd_desc_ctrl,
                   p->rd_desc_count, p->desc_words, stride);

    /* Assign DSP work-buffer addresses to write descriptors. */
    uint32_t wpos = r5 + p->wr_dsp_ptr_off;
    for (uint32_t run = 0u; run < p->wr_buf_run_count; run++) {
        const DspReverbWrBufRun *rg = &p->wr_buf_runs[run];
        uint32_t buf_addr = base[rg->xram_off];
        for (uint32_t k = 0u; k < rg->count; k++) {
            xram[wpos] = buf_addr;
            wpos += stride;
            buf_addr = (buf_addr + rg->step) & DSP56_MASK24;
        }
    }

    /* Assign DSP work-buffer addresses to read descriptors. */
    uint32_t rpos = r5 + p->rd_dsp_ptr_off;
    uint32_t rbuf = base[p->work_buf_off];
    for (uint32_t k = 0u; k < p->rd_desc_count; k++) {
        xram[rpos] = rbuf;
        rpos += stride;
        rbuf = (rbuf + p->work_buf_stride) & DSP56_MASK24;
    }

    /* Bind read descriptors to scratch delay-line bases and masks. */
    uint32_t d = r5 + p->rd_desc_off;
    uint32_t line_tbl = r5 + p->line_tbl_off;
    for (uint32_t k = 0u; k < p->rd_bind_shared_count; k++) {
        xram[d + 5u] = xram[line_tbl];
        xram[d + 6u] = xram[line_tbl + 1u];
        d += stride;
    }
    for (uint32_t k = 0u; k < p->rd_bind_pair_lines; k++) {
        uint32_t lb = xram[line_tbl++];
        uint32_t lm = xram[line_tbl++];
        for (uint32_t t = 0u; t < p->rd_bind_pair_taps; t++) {
            xram[d + 5u] = lb;
            xram[d + 6u] = lm;
            d += stride;
        }
    }
    for (uint32_t k = 0u; k < p->rd_bind_tail_count; k++) {
        xram[d + 5u] = xram[line_tbl++];
        xram[d + 6u] = xram[line_tbl++];
        d += stride;
    }

    /* Bind write descriptors 1-to-1 to scratch delay lines. */
    d = r5 + p->wr_desc_off;
    line_tbl = r5 + p->line_tbl_off;
    for (uint32_t k = 0u; k < p->wr_desc_count; k++) {
        xram[d + 5u] = xram[line_tbl++];
        xram[d + 6u] = xram[line_tbl++];
        d += stride;
    }

    /* Bind static tap groups: early primary, early secondary, diffuser, stereo. */
    rev_set_tap_batch(m, s, r5 + p->st_er0_wr_off, r5 + p->st_er0_rd_off,
                      r5 + p->st_er0_tbl_off, 0u, p->st_er0_count, stride);
    rev_set_tap_batch(m, s, r5 + p->st_er1_wr_off, r5 + p->st_er1_rd_off,
                      r5 + p->st_er1_tbl_off, base[p->st_er1_base_off],
                      p->st_er1_count, stride);
    for (uint32_t k = 0u; k < p->st_diff_count; k++) {
        rev_set_tap(m, s,
                    r5 + p->st_diff_wr_off + k * stride,
                    r5 + p->st_diff_rd_off + k * stride,
                    base[p->st_diff_tbl_off + k]);
    }
    uint32_t st_delay = base[p->st_stereo_delay_off];
    for (uint32_t k = 0u; k < p->st_stereo_count; k++) {
        rev_set_tap(m, s,
                    r5 + p->st_stereo_wr_off + k * stride,
                    r5 + p->st_stereo_rd_off + k * stride,
                    st_delay);
    }

    rev_update_dyn_taps(m, s, r5, p);
}

static void rev_step_ramp(uint32_t *xram, uint32_t r5, const DspFdnReverbParams *p)
{
    uint32_t *st = &xram[r5];
    int32_t step_idx = dsp56_sext24(st[p->ramp_step_off]);
    if (step_idx < 0) {
        return;
    }
    if ((uint32_t)step_idx == p->ramp_frames) {
        for (uint32_t i = 0u; i < p->ramp_count; i++) {
            st[p->ramp_cur_off + i] = st[p->ramp_tgt_off + i];
        }
        st[p->ramp_step_off] = DSP56_MASK24;
        return;
    }
    st[p->ramp_step_off] = (uint32_t)(step_idx + 1) & DSP56_MASK24;
    for (uint32_t i = 0u; i < p->ramp_count; i++) {
        dsp56_acc_t cur = dsp56_from_w24(st[p->ramp_cur_off + i]);
        dsp56_acc_t tgt = dsp56_from_w24(st[p->ramp_tgt_off + i]);
        uint32_t delta = dsp56_read24(dsp56_sub(cur, tgt), DSP56_SCALE_NONE);
        dsp56_acc_t scaled = dsp56_mul(p->ramp_factor, delta, false);
        st[p->ramp_cur_off + i] = dsp56_read24(dsp56_add(tgt, scaled), DSP56_SCALE_NONE);
    }
}

static void rev_step_crossfade(DspMemView *m, DspFdnReverbState *s,
                               uint32_t r5, const DspFdnReverbParams *p)
{
    uint32_t *st = &m->xram[r5];
    uint32_t active_mask = st[p->xfade_mask_off];
    if (active_mask == 0u) {
        return;
    }
    uint32_t phase = st[p->xfade_phase_off];
    if (phase == 0u) {
        if (active_mask & (1u << p->xfade_bits[0])) {
            st[p->xfade_tbl_off]    = (r5 + p->st_er0_tbl_off) & DSP56_MASK24;
            st[p->xfade_wr_off]     = (r5 + p->st_er0_wr_off) & DSP56_MASK24;
            st[p->xfade_rd_off]     = (r5 + p->st_er0_rd_off) & DSP56_MASK24;
            st[p->xfade_wr_inc_off] = 0u;
        } else if (active_mask & (1u << p->xfade_bits[1])) {
            uint32_t src_tbl = (r5 + p->st_er1_tbl_off) & DSP56_MASK24;
            uint32_t dst_tbl = (r5 + p->xfade_er1_tmp_off) & DSP56_MASK24;
            uint32_t er_base = st[p->st_er1_base_off];
            st[p->xfade_wr_off]     = (r5 + p->st_er1_wr_off) & DSP56_MASK24;
            st[p->xfade_rd_off]     = (r5 + p->st_er1_rd_off) & DSP56_MASK24;
            st[p->xfade_tbl_off]    = dst_tbl;
            st[p->xfade_wr_inc_off] = 0u;
            for (uint32_t k = 0u; k < p->st_er1_count; k++) {
                dsp56_acc_t sum = dsp56_add(dsp56_from_w24(m->xram[src_tbl + k]),
                                            dsp56_from_w24(er_base));
                m->xram[dst_tbl + k] = dsp56_read24(sum, DSP56_SCALE_NONE);
            }
        } else if (active_mask & (1u << p->xfade_bits[2])) {
            st[p->xfade_tbl_off]    = (r5 + p->st_diff_tbl_off) & DSP56_MASK24;
            st[p->xfade_wr_off]     = (r5 + p->st_diff_wr_off) & DSP56_MASK24;
            st[p->xfade_rd_off]     = (r5 + p->st_diff_rd_off) & DSP56_MASK24;
            st[p->xfade_wr_inc_off] = p->desc_stride & DSP56_MASK24;
        } else if (active_mask & (1u << p->xfade_bits[3])) {
            uint32_t tmp_s = (r5 + p->xfade_stereo_tmp_off) & DSP56_MASK24;
            st[p->xfade_wr_off]     = (r5 + p->st_stereo_wr_off) & DSP56_MASK24;
            st[p->xfade_rd_off]     = (r5 + p->st_stereo_rd_off) & DSP56_MASK24;
            st[p->xfade_tbl_off]    = tmp_s;
            st[p->xfade_wr_inc_off] = p->desc_stride & DSP56_MASK24;
            for (uint32_t k = 0u; k < p->st_stereo_count; k++) {
                m->xram[tmp_s + k] = st[p->st_stereo_delay_off];
            }
        } else if (active_mask & (1u << p->xfade_bits[4])) {
            /* Last stage: the program's reset routine stops the ramp and clears
             * phase AND mask before the shared "phase = 0; mask <<= 1" tail, so
             * the shift sees 0 and the sequence ends (mask stays 0). Shifting the
             * old mask instead kept the sequence running past the last stage and
             * walked the target descriptor off the table. */
            st[p->ramp_step_off]   = DSP56_MASK24;
            st[p->xfade_phase_off] = 0u;
            st[p->xfade_mask_off]  = 0u;
            return;
        } else {
            st[p->xfade_rd_off] = (st[p->xfade_rd_off] + p->desc_stride) & DSP56_MASK24;
            st[p->xfade_wr_off] = (st[p->xfade_wr_off] + st[p->xfade_wr_inc_off]) & DSP56_MASK24;
        }
        st[p->xfade_step_off] = p->xfade_fade_out_step & DSP56_MASK24;
        st[p->xfade_gain_off] = p->xfade_init_gain & DSP56_MASK24;
    } else if (phase == p->xfade_phase_mid) {
        st[p->xfade_tbl_off] = (st[p->xfade_tbl_off] + 1u) & DSP56_MASK24;
        /* Match interpreter's unconditional clr a on IFcc. */
        rev_set_tap(m, s, st[p->xfade_wr_off], st[p->xfade_rd_off], 0u);
        st[p->xfade_step_off] = p->xfade_fade_in_step & DSP56_MASK24;
    } else if (phase == p->xfade_phase_end) {
        st[p->xfade_phase_off] = 0u;
        st[p->xfade_mask_off]  = dsp56_read24(dsp56_asl(dsp56_from_w24(active_mask), 1),
                                              DSP56_SCALE_NONE);
        return;
    }

    uint32_t target_desc = st[p->xfade_rd_off];
    if (!rev_x_ok(m, target_desc, 4u)) {
        s->fault = true;
        return;
    }
    uint32_t *samples = rev_span(m, s, m->xram[target_desc + 3u], p->work_buf_stride);
    dsp56_acc_t gain_acc  = dsp56_from_w24(st[p->xfade_gain_off]);
    dsp56_acc_t gain_step = dsp56_from_w24(st[p->xfade_step_off]);
    for (uint32_t k = 0u; k < p->work_buf_stride; k++) {
        uint32_t w = dsp56_read24(gain_acc, DSP56_SCALE_NONE);
        samples[k] = dsp56_read24(dsp56_mul(w, samples[k], false), DSP56_SCALE_NONE);
        gain_acc = dsp56_add(gain_acc, gain_step);
    }
    st[p->xfade_gain_off]  = dsp56_read24(gain_acc, DSP56_SCALE_NONE);
    st[p->xfade_phase_off] = dsp56_read24(
        dsp56_add(dsp56_from_w24(st[p->xfade_phase_off]), dsp56_from_w24(p->work_buf_stride)),
        DSP56_SCALE_NONE);
}

static void rev_mix_pair_4ch(const uint32_t *gains, const uint32_t *er,
                             const uint32_t *fdn, const uint32_t *refl,
                             uint32_t *dst, uint32_t y0, uint32_t y1, int shift)
{
    uint32_t g0 = gains[0], g1 = gains[1];
    uint32_t y1h = dsp56_read24(dsp56_asr_emu(dsp56_from_w24(y1), 1), DSP56_SCALE_NONE);
    for (uint32_t i = 0u; i < 16u; i++) {
        dsp56_acc_t b = dsp56_mul(er[16u + i], g1, false);
        dsp56_acc_t a = dsp56_mul(er[i], g0, false);
        /* Match interpreter's emu_macr_p_x1_y0_b (no rounding on B's FDN MAC). */
        b = dsp56_mac(b, fdn[16u + i], y0, false);
        a = dsp56_rnd(dsp56_mac(a, fdn[i], y0, false), DSP56_SCALE_NONE);
        b = dsp56_rnd(dsp56_mac(b, y1h, refl[i], false), DSP56_SCALE_NONE);
        a = dsp56_rnd(dsp56_mac(a, y1h, refl[i], false), DSP56_SCALE_NONE);
        dst[16u + i] = dsp56_read24(dsp56_asl(b, shift), DSP56_SCALE_NONE);
        dst[i]       = dsp56_read24(dsp56_asl(a, shift), DSP56_SCALE_NONE);
    }
}

static void rev_mix_single_2ch(const uint32_t *gains, const uint32_t *er,
                               const uint32_t *fdn, const uint32_t *refl,
                               uint32_t *dst, uint32_t y0, uint32_t y1, int shift)
{
    uint32_t g0 = gains[0], g1 = gains[1];
    for (uint32_t i = 0u; i < 16u; i++) {
        dsp56_acc_t a = dsp56_mul(er[16u + i], g1, false);
        a = dsp56_rnd(dsp56_mac(a, er[i], g0, false), DSP56_SCALE_NONE);
        a = dsp56_rnd(dsp56_mac(a, fdn[16u + i], y0, false), DSP56_SCALE_NONE);
        a = dsp56_rnd(dsp56_mac(a, fdn[i], y0, false), DSP56_SCALE_NONE);
        a = dsp56_rnd(dsp56_mac(a, y1, refl[i], false), DSP56_SCALE_NONE);
        dst[i] = dsp56_read24(dsp56_asl(a, shift), DSP56_SCALE_NONE);
    }
}

void dsp_block_fdn_reverb(DspMemView *mem, const DspGpStage *st,
                          const DspParamSet *ps, DspFdnReverbState *state,
                          uint32_t nsamples)
{
    (void)ps;
    if (!mem || !st || !state || nsamples < 32u) {
        return;
    }
    const DspFdnReverbParams *p = &st->u.fdn_reverb;
    if (p->work_buf_count == 0u || p->work_buf_count > DSP_PARAMS_REV_MAX_WBUF ||
        p->work_buf_stride > DSP_REVERB_SINK_WORDS) {
        state->fault = true;
        return;
    }
    uint32_t *xram = mem->xram;
    uint32_t r5 = st->xram_base;
    if (!state->layout_checked) {
        state->layout_checked = true;
        state->layout_ok = rev_layout_ok(mem, r5, p);
    }
    if (!state->layout_ok) {
        state->fault = true;
        return;
    }
    uint32_t *base = &xram[r5];

    /* One-time initialization if flags bit 0 is clear. */
    uint32_t flags = base[p->flags_xram_off];
    if ((flags & 1u) == 0u) {
        base[p->flags_xram_off] = flags | 1u;
        rev_init_all(mem, state, r5, p);
    }

    /* Check dynamic parameter update trigger flag. */
    flags = base[p->flags_xram_off];
    if (flags & (1u << p->ramp_trigger_bit)) {
        base[p->flags_xram_off] = flags & ~(1u << p->ramp_trigger_bit);
        rev_init_buffers(xram, r5, p);
        base[p->ramp_step_off]   = 0u;
        base[p->xfade_phase_off] = 0u;
        base[p->xfade_mask_off]  = 1u;
        rev_update_dyn_taps(mem, state, r5, p);
    }

    /* Read circular scratch taps into work buffers. */
    rev_run_dma_chain(mem, state, r5 + p->rd_desc_off);

    /* Input scale, 1-pole HF damping LPF, 2:1 decimation. */
    uint32_t *in_buf = rev_span(mem, state, base[p->in_ptr_off], 32u);
    vec16_scale(in_buf + 0u,  p->input_scale);
    vec16_scale(in_buf + 16u, p->input_scale);
    vec16_lpf1(in_buf + 0u,  &base[p->input_lpf_off]);
    vec16_lpf1(in_buf + 16u, &base[p->input_lpf_off]);
    for (uint32_t i = 0u; i < 16u; i++) {
        in_buf[i] = in_buf[i * 2u];
    }

    /* Advance gain smoother & tap crossfader. */
    rev_step_ramp(xram, r5, p);
    rev_step_crossfade(mem, state, r5, p);

    uint32_t *wbuf[DSP_PARAMS_REV_MAX_WBUF];
    for (uint32_t k = 0u; k < p->work_buf_count; k++) {
        wbuf[k] = rev_span(mem, state, base[p->work_buf_off + k], 32u);
    }

    /* Execute extracted routing & filter graph over work buffers. */
    uint32_t n_fdn = p->fdn_count;
    for (uint32_t op_i = 0u; op_i < p->op_count; op_i++) {
        const DspReverbOp *op = &p->ops[op_i];
        switch (op->kind) {
        case DSP_REV_OP_ADD:
            vec16_add_inplace(wbuf[op->src_a], wbuf[op->dst]);
            break;
        case DSP_REV_OP_SUM2:
            vec16_sum2(wbuf[op->src_a], wbuf[op->src_b], wbuf[op->dst]);
            break;
        case DSP_REV_OP_SCALE:
            vec16_scale(wbuf[op->dst], base[op->param_off]);
            break;
        case DSP_REV_OP_COPY:
            memcpy(wbuf[op->dst], wbuf[op->src_a], 16u * sizeof(uint32_t));
            break;
        case DSP_REV_OP_COPY_IN:
            memcpy(wbuf[op->dst], in_buf, 16u * sizeof(uint32_t));
            break;
        case DSP_REV_OP_LPF1:
            vec16_lpf1(wbuf[op->dst], &base[op->param_off]);
            break;
        case DSP_REV_OP_MACR_ACC:
            vec16_macr_acc(wbuf[op->src_a], wbuf[op->dst], base[op->param_off]);
            break;
        case DSP_REV_OP_FDN_MAT:
            for (uint32_t ch = 0u; ch < n_fdn; ch++) {
                const uint32_t *weights = &base[op->param_off - ch];
                uint32_t *dst_ch = wbuf[op->dst + ch];
                for (uint32_t i = 0u; i < 16u; i++) {
                    dsp56_acc_t acc = 0ull;
                    for (uint32_t k = 0u; k < n_fdn; k++) {
                        acc = dsp56_rnd(
                            dsp56_mac(acc, weights[k], wbuf[op->src_a + k][i], false),
                            DSP56_SCALE_NONE);
                    }
                    dst_ch[i] = dsp56_read24(acc, DSP56_SCALE_NONE);
                }
            }
            break;
        default:
            break;
        }
    }

    /* Output mix & 2:1 ZOH upsample accumulate onto output mixbins. */
    uint32_t out_ch = base[p->out_ch_off];
    uint32_t y0 = base[p->mix_gain_y0_off];
    uint32_t y1 = base[p->mix_gain_y1_off];
    int oshift = (int)p->out_shift;
    for (uint32_t mp = 0u; mp < p->mix_pair_count; mp++) {
        const DspReverbMixPair *m = &p->mix_pairs[mp];
        if (out_ch == 4u) {
            rev_mix_pair_4ch(&base[m->gain_off], wbuf[m->er_buf], wbuf[m->fdn_buf],
                             wbuf[m->refl_buf], wbuf[m->dst_buf_4ch], y0, y1, oshift);
        } else {
            rev_mix_single_2ch(&base[m->gain_off], wbuf[m->er_buf], wbuf[m->fdn_buf],
                               wbuf[m->refl_buf], wbuf[m->dst_buf_2ch], y0, y1, oshift);
        }
    }

    uint32_t start_idx = (out_ch == 4u) ? 0u : p->out_2ch_start;
    for (uint32_t idx = start_idx; idx < p->out_route_count; idx++) {
        const DspReverbOutRoute *rt = &p->out_routes[idx];
        uint32_t *up = wbuf[rt->up_buf];
        uint32_t *dst = rev_span(mem, state, base[rt->out_ptr_off], 32u);
        const uint32_t *src = wbuf[rt->src_buf];
        for (uint32_t i = 0u; i < 16u; i++) {
            up[i * 2u + 0u] = src[i];
            up[i * 2u + 1u] = src[i];
        }
        vec16_add_inplace(up + 0u,  dst + 0u);
        vec16_add_inplace(up + 16u, dst + 16u);
    }

    /* Write updated delay lines back to circular scratch. */
    rev_run_dma_chain(mem, state, r5 + p->wr_desc_off);
}
