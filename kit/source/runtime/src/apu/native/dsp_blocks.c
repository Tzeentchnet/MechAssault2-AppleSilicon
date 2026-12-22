/*
 * Generic parameterised GP DSP building block implementations.
 *
 * Portable C99, exact DSP56300 fixed-point arithmetic via dsp56k_arith.h.
 * Every mutable gain, coefficient, delay length, and routing pointer is read
 * from live XRAM at its extracted offset on each frame.
 */

#include "dsp_blocks.h"

#include <string.h>

void dsp_block_splitter(DspMemView *mem, const DspGpStage *st, uint32_t nsamples)
{
    if (!mem || !st) {
        return;
    }
    const DspSplitterParams *p = &st->u.splitter;
    uint32_t base = st->xram_base;
    uint32_t flags = dsp_mem_read_x(mem, base + p->flags_off);
    if ((flags & 1u) == 0u) {
        flags |= 1u;
        dsp_mem_write_x(mem, base + p->flags_off, flags);
    }
    uint32_t nout = dsp_mem_read_x(mem, base + p->num_outs_off);
    if (nout == 0u) {
        return;
    }
    if (nout > DSP_PARAMS_MAX_OUTS) {
        nout = DSP_PARAMS_MAX_OUTS;
    }
    uint32_t in_addr = dsp_mem_read_x(mem, base + p->in_addr_off);
    bool accumulate = (flags & (1u << p->mix_bit)) != 0u;

    for (uint32_t ch = 0u; ch < nout; ch++) {
        uint32_t dst_base = dsp_mem_read_x(mem, base + p->out_addrs_off + ch);
        uint32_t gain = dsp_mem_read_x(mem, base + p->gains_off + ch) & DSP56_MASK24;
        for (uint32_t i = 0u; i < nsamples; i++) {
            uint32_t src = dsp_mem_read_x(mem, in_addr + i);
            dsp56_acc_t acc = dsp56_mul(src, gain, false);
            if (accumulate) {
                uint32_t cur = dsp_mem_read_x(mem, dst_base + i);
                acc = dsp56_add(acc, dsp56_from_w24(cur));
            }
            uint32_t out = dsp56_read24(acc, DSP56_SCALE_NONE);
            dsp_mem_write_x(mem, dst_base + i, out);
        }
    }
}

void dsp_block_mix2to1(DspMemView *mem, const DspGpStage *st, uint32_t nsamples)
{
    if (!mem || !st) {
        return;
    }
    const DspMix2To1Params *p = &st->u.mix2to1;
    uint32_t base = st->xram_base;
    uint32_t flags = dsp_mem_read_x(mem, base + p->flags_off);
    if ((flags & 1u) == 0u) {
        flags |= 1u;
        dsp_mem_write_x(mem, base + p->flags_off, flags);
    }
    uint32_t in_a_addr = dsp_mem_read_x(mem, base + p->in_a_off);
    uint32_t in_b_addr = dsp_mem_read_x(mem, base + p->in_b_off);
    uint32_t out_addr  = dsp_mem_read_x(mem, base + p->out_off);
    uint32_t ga = dsp_mem_read_x(mem, base + p->gain_a_off) & DSP56_MASK24;
    uint32_t gb = dsp_mem_read_x(mem, base + p->gain_b_off) & DSP56_MASK24;
    bool accumulate = (flags & (1u << p->mix_bit)) != 0u;

    for (uint32_t i = 0u; i < nsamples; i++) {
        uint32_t sa = dsp_mem_read_x(mem, in_a_addr + i);
        uint32_t sb = dsp_mem_read_x(mem, in_b_addr + i);
        dsp56_acc_t acc = dsp56_mul(sa, ga, false);
        acc = dsp56_mac(acc, sb, gb, false);
        if (accumulate) {
            uint32_t cur = dsp_mem_read_x(mem, out_addr + i);
            acc = dsp56_add(acc, dsp56_from_w24(cur));
        }
        uint32_t out = dsp56_read24(acc, DSP56_SCALE_NONE);
        dsp_mem_write_x(mem, out_addr + i, out);
    }
}

static dsp56_acc_t run_df1_biquad(uint32_t x0, const uint32_t c[5],
                                  uint32_t *xz1, uint32_t *xz2,
                                  uint32_t *yz1, uint32_t *yz2,
                                  uint32_t scale_mode, uint32_t *y_out)
{
    /* Direct-Form-I: y[n] = b0*x[n] + b1*x[n-1] + b2*x[n-2] + a1*y[n-1] + a2*y[n-2] */
    dsp56_acc_t acc = dsp56_mul(x0, c[0], false);
    acc = dsp56_mac(acc, *xz1, c[1], false);
    acc = dsp56_mac(acc, *xz2, c[2], false);
    acc = dsp56_mac(acc, *yz1, c[3], false);
    acc = dsp56_mac(acc, *yz2, c[4], false);

    uint32_t y0 = dsp56_read24(acc, scale_mode);
    *xz2 = *xz1;
    *xz1 = x0;
    *yz2 = *yz1;
    *yz1 = y0;
    if (y_out) {
        *y_out = y0;
    }
    return acc;
}

void dsp_block_dual_biquad(DspMemView *mem, const DspGpStage *st,
                           DspDualBiquadState *state, uint32_t nsamples)
{
    if (!mem || !st || !state) {
        return;
    }
    const DspDualBiquadParams *p = &st->u.dual_biquad;
    uint32_t base = st->xram_base;
    uint32_t flags = dsp_mem_read_x(mem, base + p->flags_off);
    if ((flags & 1u) == 0u) {
        flags |= 1u;
        dsp_mem_write_x(mem, base + p->flags_off, flags);
        dsp_mem_write_x(mem, base + p->mid_gain_off, p->mid_gain_init & DSP56_MASK24);
    }

    uint32_t in_addr  = dsp_mem_read_x(mem, base + p->in_addr_off);
    uint32_t out_addr = dsp_mem_read_x(mem, base + p->out_addr_off);
    uint32_t mid_gain = dsp_mem_read_x(mem, base + p->mid_gain_off) & DSP56_MASK24;
    bool accumulate   = (flags & (1u << p->mix_bit)) != 0u;

    uint32_t bq1[5];
    uint32_t bq2[5];
    for (uint32_t k = 0u; k < 5u; k++) {
        bq1[k] = dsp_mem_read_x(mem, base + p->bq1_off + k) & DSP56_MASK24;
        bq2[k] = dsp_mem_read_x(mem, base + p->bq2_off + k) & DSP56_MASK24;
    }

    /* The DF1 history lives where the program keeps it: Y memory at the address in
     * X:(base+hist_ptr_off), stage 1 x1,x2,y1,y2 then stage 2 x1,x2,y1,y2. Native
     * and interpreted frames therefore share one state and can follow each other. */
    uint32_t yh = dsp_mem_read_x(mem, base + p->hist_ptr_off) & 0xFFFFu;
    DspDualBiquadState *h = state;
    h->x1_z1 = dsp_mem_read_y(mem, yh + 0u);
    h->x1_z2 = dsp_mem_read_y(mem, yh + 1u);
    h->y1_z1 = dsp_mem_read_y(mem, yh + 2u);
    h->y1_z2 = dsp_mem_read_y(mem, yh + 3u);
    h->x2_z1 = dsp_mem_read_y(mem, yh + 4u);
    h->x2_z2 = dsp_mem_read_y(mem, yh + 5u);
    h->y2_z1 = dsp_mem_read_y(mem, yh + 6u);
    h->y2_z2 = dsp_mem_read_y(mem, yh + 7u);
    uint32_t saved = dsp_mem_read_x(mem, base + p->save_off);

    for (uint32_t i = 0u; i < nsamples; i++) {
        uint32_t x0 = dsp_mem_read_x(mem, in_addr + i);
        /* The program saves the output buffer's previous sample before it uses the
         * buffer as stage scratch (it adds it back when accumulating). */
        saved = dsp_mem_read_x(mem, out_addr + i);
        uint32_t y1 = 0u;
        run_df1_biquad(x0, bq1,
                       &state->x1_z1, &state->x1_z2,
                       &state->y1_z1, &state->y1_z2,
                       p->stage1_scale, &y1);

        dsp56_acc_t mid = dsp56_from_w24(y1);
        if (p->pre_shift > 0u) {
            mid = dsp56_asl(mid, (int)p->pre_shift);
        }
        uint32_t mid_w = dsp56_read24(mid, DSP56_SCALE_NONE);
        dsp56_acc_t gained = dsp56_mul(mid_w, mid_gain, false);
        uint32_t x2 = dsp56_read24(gained, DSP56_SCALE_NONE);

        uint32_t y2 = 0u;
        dsp56_acc_t acc2 = run_df1_biquad(x2, bq2,
                                          &state->x2_z1, &state->x2_z2,
                                          &state->y2_z1, &state->y2_z2,
                                          p->stage2_scale, &y2);

        if (accumulate) {
            uint32_t cur = dsp_mem_read_x(mem, out_addr + i);
            acc2 = dsp56_add(acc2, dsp56_from_w24(cur));
        }
        uint32_t out = dsp56_read24(acc2, p->out_scale);
        dsp_mem_write_x(mem, out_addr + i, out);
    }
    if (nsamples > 0u) {
        dsp_mem_write_x(mem, base + p->save_off, saved);
    }
    dsp_mem_write_y(mem, yh + 0u, h->x1_z1);
    dsp_mem_write_y(mem, yh + 1u, h->x1_z2);
    dsp_mem_write_y(mem, yh + 2u, h->y1_z1);
    dsp_mem_write_y(mem, yh + 3u, h->y1_z2);
    dsp_mem_write_y(mem, yh + 4u, h->x2_z1);
    dsp_mem_write_y(mem, yh + 5u, h->x2_z2);
    dsp_mem_write_y(mem, yh + 6u, h->y2_z1);
    dsp_mem_write_y(mem, yh + 7u, h->y2_z2);
}

void dsp_block_comb_delay(DspMemView *mem, const DspGpStage *st,
                          DspCombState *state, uint32_t nsamples)
{
    (void)state;
    if (!mem || !st) {
        return;
    }
    const DspCombDelayParams *p = &st->u.comb_delay;
    uint32_t base = st->xram_base;
    uint32_t flags = dsp_mem_read_x(mem, base + p->flags_off);
    uint32_t y_base = dsp_mem_read_x(mem, base + p->y_base_off);
    uint32_t y_size = dsp_mem_read_x(mem, base + p->y_size_off);
    if (y_size == 0u) {
        return;
    }
    if ((flags & 1u) == 0u) {
        flags |= 1u;
        dsp_mem_write_x(mem, base + p->flags_off, flags);
        dsp_mem_write_x(mem, base + p->wr_off, y_base);
        dsp_mem_write_x(mem, base + p->y_end_off, y_base + y_size);
        dsp_mem_write_x(mem, base + p->in_ptr_off, dsp_mem_read_x(mem, base + p->in_src_off));
        dsp_mem_write_x(mem, base + p->mod_ptr_off, dsp_mem_read_x(mem, base + p->mod_src_off));
        dsp_mem_write_x(mem, base + p->out_ptr_off, dsp_mem_read_x(mem, base + p->out_src_off));
    }
    uint32_t wr       = dsp_mem_read_x(mem, base + p->wr_off);
    uint32_t y_end    = dsp_mem_read_x(mem, base + p->y_end_off);
    uint32_t in_addr  = dsp_mem_read_x(mem, base + p->in_ptr_off);
    uint32_t mod_addr = dsp_mem_read_x(mem, base + p->mod_ptr_off);
    uint32_t out_addr = dsp_mem_read_x(mem, base + p->out_ptr_off);
    uint32_t wet_gain = dsp_mem_read_x(mem, base + p->wet_gain_off);
    uint32_t depth    = dsp_mem_read_x(mem, base + p->depth_off);
    bool mix_out      = (flags & (1u << p->mix_bit)) != 0u;

    for (uint32_t i = 0u; i < nsamples; i++) {
        uint32_t dry = dsp_mem_read_x(mem, in_addr + i);
        uint32_t mod_s = dsp_mem_read_x(mem, mod_addr + i);

        dsp56_acc_t rd_acc = dsp56_mul(depth, mod_s, false);
        rd_acc = dsp56_sub(rd_acc, dsp56_from_w24(depth));
        rd_acc = dsp56_add(rd_acc, dsp56_from_w24(wr));
        int64_t rd_s = dsp56_sext56(rd_acc);
        int64_t end_s = dsp56_sext56(dsp56_from_w24(y_end));
        int64_t base_s = dsp56_sext56(dsp56_from_w24(y_base));
        if (rd_s > end_s) {
            rd_acc = dsp56_sub(rd_acc, dsp56_from_w24(y_size));
        } else if (rd_s < base_s) {
            rd_acc = dsp56_add(rd_acc, dsp56_from_w24(y_size));
        }
        uint32_t rd = dsp56_read24(rd_acc, DSP56_SCALE_NONE) & 0xFFFFu;

        uint32_t delayed = dsp_mem_read_y(mem, rd);
        dsp56_acc_t out_acc = dsp56_add(dsp56_mul(wet_gain, delayed, false),
                                        dsp56_from_w24(dry));

        dsp_mem_write_y(mem, wr, dry);
        uint32_t next_wr = (wr + 1u) & 0xFFFFu;
        wr = (next_wr > y_end) ? y_base : next_wr;

        uint32_t dst_addr = out_addr + i;
        if (mix_out) {
            out_acc = dsp56_add(out_acc, dsp56_from_w24(dsp_mem_read_x(mem, dst_addr)));
        }
        dsp_mem_write_x(mem, dst_addr, dsp56_read24(out_acc, DSP56_SCALE_NONE));
    }
    dsp_mem_write_x(mem, base + p->wr_off, wr);
}

void dsp_block_xtalk(DspMemView *mem, const DspGpStage *st,
                     DspXtalkState *state, uint32_t nsamples)
{
    if (!mem || !st || !state) {
        return;
    }
    const DspXtalkParams *p = &st->u.xtalk;
    uint32_t base = st->xram_base;
    uint32_t flags = dsp_mem_read_x(mem, base + p->flags_xram_off);
    if ((flags & 1u) == 0u) {
        flags |= 1u;
        dsp_mem_write_x(mem, base + p->flags_xram_off, flags);
        dsp_mem_write_x(mem, base + p->iir_a1_off, p->iir_a1_init & DSP56_MASK24);
        dsp_mem_write_x(mem, base + p->iir_b0_off, p->iir_b0_init & DSP56_MASK24);
    }
    bool enabled = (flags & (1u << p->enable_bit)) != 0u;
    uint32_t iir_a1 = dsp_mem_read_x(mem, base + p->iir_a1_off) & DSP56_MASK24;
    uint32_t iir_b0 = dsp_mem_read_x(mem, base + p->iir_b0_off) & DSP56_MASK24;
    uint32_t dlen = p->delay_len;
    if (dlen == 0u || dlen > 64u) {
        return;
    }

    for (uint32_t pair = 0u; pair < p->num_pairs && pair < 2u; pair++) {
        uint32_t in_l_addr  = dsp_mem_read_x(mem, base + p->in_addrs_off + pair * 2u);
        uint32_t in_r_addr  = dsp_mem_read_x(mem, base + p->in_addrs_off + pair * 2u + 1u);
        uint32_t out_l_addr = dsp_mem_read_x(mem, base + p->out_addrs_off + pair * 2u);
        uint32_t out_r_addr = dsp_mem_read_x(mem, base + p->out_addrs_off + pair * 2u + 1u);
        /* Delay lines, filter states and position live where the program keeps
         * them (X memory), so native and interpreted frames share one state. */
        uint32_t dl    = base + p->pair_dl_off[pair];
        uint32_t dr    = base + p->pair_dr_off[pair];
        uint32_t zl    = base + p->pair_z_off[pair];
        uint32_t zr    = zl + p->z_r_rel;
        uint32_t pos_a = base + p->pair_pos_off[pair];
        uint32_t pos = dsp_mem_read_x(mem, pos_a);
        uint32_t fl  = dsp_mem_read_x(mem, zl);
        uint32_t fr  = dsp_mem_read_x(mem, zr);
        (void)state;

        for (uint32_t i = 0u; i < nsamples; i++) {
            /* 1-pole IIR on delayed post-crossfeed channels (L->R and R->L). */
            dsp56_acc_t acc_r = dsp56_add(dsp56_mul(iir_a1, fl, false),
                                          dsp56_mul(iir_b0, dsp_mem_read_x(mem, dl + pos), false));
            fl = dsp56_read24(acc_r, DSP56_SCALE_NONE);

            dsp56_acc_t acc_l = dsp56_add(dsp56_mul(iir_a1, fr, false),
                                          dsp56_mul(iir_b0, dsp_mem_read_x(mem, dr + pos), false));
            fr = dsp56_read24(acc_l, DSP56_SCALE_NONE);

            uint32_t xl = dsp_mem_read_x(mem, in_l_addr + i);
            uint32_t xr = dsp_mem_read_x(mem, in_r_addr + i);

            acc_l = dsp56_add(acc_l, dsp56_from_w24(xl));
            acc_r = dsp56_add(acc_r, dsp56_from_w24(xr));

            dsp_mem_write_x(mem, dl + pos, dsp56_read24(acc_l, DSP56_SCALE_NONE));
            dsp_mem_write_x(mem, dr + pos, dsp56_read24(acc_r, DSP56_SCALE_NONE));

            if (!enabled) {
                acc_l = dsp56_from_w24(xl);
                acc_r = dsp56_from_w24(xr);
            }

            uint32_t cur_l = dsp_mem_read_x(mem, out_l_addr + i);
            uint32_t cur_r = dsp_mem_read_x(mem, out_r_addr + i);
            acc_l = dsp56_add(acc_l, dsp56_from_w24(cur_l));
            acc_r = dsp56_add(acc_r, dsp56_from_w24(cur_r));

            dsp_mem_write_x(mem, out_l_addr + i, dsp56_read24(acc_l, DSP56_SCALE_NONE));
            dsp_mem_write_x(mem, out_r_addr + i, dsp56_read24(acc_r, DSP56_SCALE_NONE));

            /* The program's "n3 + 1; if >= len then 0" (a stray position past the
             * line is stepped the same way; every access is bounds-checked). */
            pos = (pos + 1u) & DSP56_MASK24;
            if (pos >= dlen) {
                pos = 0u;
            }
        }
        dsp_mem_write_x(mem, pos_a, pos);
        dsp_mem_write_x(mem, zl, fl);
        dsp_mem_write_x(mem, zr, fr);
    }
}

void dsp_block_decimator(DspMemView *mem, const DspGpStage *st,
                         DspDecimState *state, uint32_t nsamples)
{
    if (!mem || !st || !state) {
        return;
    }
    const DspDecimatorParams *p = &st->u.decimator;
    uint32_t base = st->xram_base;
    uint32_t flags = dsp_mem_read_x(mem, base + p->flags_off);
    if ((flags & 1u) == 0u) {
        dsp_mem_write_x(mem, base + p->flags_off, flags | 1u);
        dsp_mem_write_x(mem, base + p->phase_off, 1u);
    }
    uint32_t in_addr  = dsp_mem_read_x(mem, base + p->in_addr_off);
    uint32_t out_addr = dsp_mem_read_x(mem, base + p->out_addr_off);
    uint32_t phase    = dsp_mem_read_x(mem, base + p->phase_off);
    uint32_t ratio    = dsp_mem_read_x(mem, base + p->ratio_off);
    uint32_t gain     = dsp_mem_read_x(mem, base + p->gain_xram_off) & DSP56_MASK24;
    if (ratio == 0u) {
        return;
    }

    uint8_t dma_buf[32 * 4];
    uint32_t out_count = 0u;

    for (uint32_t i = 0u; i < nsamples; i++) {
        uint32_t s = dsp_mem_read_x(mem, in_addr + i);
        if (phase >= ratio) {
            phase = 0u;
            dsp56_acc_t acc = dsp56_mul(s, gain, false);
            uint32_t s_trunc = dsp56_read24(acc, DSP56_SCALE_NONE);
            dsp56_acc_t add_term = dsp56_from_w24(s_trunc);
            for (uint32_t k = 0u; k < p->post_mul_count; k++) {
                acc = dsp56_add(acc, add_term);
            }
            uint32_t out = dsp56_read24(acc, DSP56_SCALE_NONE);
            dsp_mem_write_x(mem, out_addr + out_count, out);

            uint32_t w = out << 8;
            dma_buf[out_count * 4u + 0u] = (uint8_t)(w & 0xFFu);
            dma_buf[out_count * 4u + 1u] = (uint8_t)((w >> 8) & 0xFFu);
            dma_buf[out_count * 4u + 2u] = (uint8_t)((w >> 16) & 0xFFu);
            dma_buf[out_count * 4u + 3u] = (uint8_t)((w >> 24) & 0xFFu);
            out_count++;
        }
        phase++;
    }
    dsp_mem_write_x(mem, base + p->phase_off, phase);
    (void)dma_buf;

    /* As the program does every frame: the sample count goes into its output DMA
     * descriptor in X memory and that descriptor is run (a circular scratch
     * chain; the DMA engine writes the ring offset back into the descriptor). */
    if (p->desc_off != 0u) {
        dsp_mem_write_x(mem, base + p->desc_off + p->count_slot, out_count);
        if (!dsp_dma_run_chain(mem, base + p->desc_off, 4u)) {
            state->fault = true;
        }
        return;
    }

    if (out_count > 0u && mem->scratch_rw && p->ring_bytes >= 4u) {
        uint32_t bytes = out_count * 4u;
        uint32_t pos = state->ring_pos % p->ring_bytes;
        uint32_t first = p->ring_bytes - pos;
        if (first > bytes) {
            first = bytes;
        }
        mem->scratch_rw(mem->scratch_opaque, dma_buf,
                        st->scratch_base + pos, first, true);
        if (bytes > first) {
            mem->scratch_rw(mem->scratch_opaque, dma_buf + first,
                            st->scratch_base, bytes - first, true);
        }
        state->ring_pos = (pos + bytes) % p->ring_bytes;
    }
}

/* Run a DSP DMA descriptor chain from X memory exactly as the DSP DMA engine does
 * (dsp/dsp_dma.c dsp_dma_run), for the forms the GP programs use: no interleave,
 * scratch buffer 0xE (circular) or 0xF (linear), 16-bit or 24-in-32-bit items, X or
 * Y memory. Every DSP memory access goes through the bounds-checked accessors, and
 * the chain is capped at max_nodes. Returns false if a node has any other form
 * (the interpreter itself would stop there) or the cap is hit. */
bool dsp_dma_run_chain(DspMemView *m, uint32_t head, uint32_t max_nodes)
{
    if (!m->scratch_rw) {
        return false;
    }
    uint32_t next = head & DSP56_MASK24;
    uint32_t nodes = 0u;
    uint8_t io[64];

    while ((next & 0x4000u) == 0u) {
        if (++nodes > max_nodes) {
            return false;
        }
        uint32_t node = next & 0x3FFFu;
        if (node + 6u >= 0x1800u) {
            return false; /* descriptors in Y/P memory: not used by these programs */
        }
        next              = dsp_mem_read_x(m, node + 0u);
        uint32_t control  = dsp_mem_read_x(m, node + 1u);
        uint32_t count    = dsp_mem_read_x(m, node + 2u);
        uint32_t dsp_off  = dsp_mem_read_x(m, node + 3u);
        uint32_t scr_off  = dsp_mem_read_x(m, node + 4u);
        uint32_t scr_base = dsp_mem_read_x(m, node + 5u);
        uint32_t scr_size = dsp_mem_read_x(m, node + 6u) + 1u;

        bool interleave = (control & 1u) != 0u;
        bool to_scratch = (control & 2u) != 0u;
        uint32_t unk2   = (control >> 2) & 3u;
        bool writeback  = ((control >> 4) & 1u) != 0u;
        uint32_t buf_id = (control >> 5) & 0xFu;
        uint32_t format = (control >> 10) & 7u;
        bool unk13      = ((control >> 13) & 1u) != 0u;
        uint32_t item;
        if (format == 1u) {
            item = 2u;
        } else if (format == 2u || format == 6u) {
            item = 4u;
        } else {
            return false;
        }
        if (interleave || unk2 != 0u || unk13 || (buf_id != 0xEu && buf_id != 0xFu)) {
            return false;
        }
        bool y_space = false;
        uint32_t addr = dsp_off;
        if (dsp_off < 0x1800u) {
            if (dsp_off + count >= 0x1800u) {
                return false;
            }
        } else if (dsp_off < 0x2000u) {
            if (dsp_off + count >= 0x2000u) {
                return false;
            }
            y_space = true;
            addr = dsp_off - 0x1800u;
        } else {
            return false; /* P memory */
        }

        if (buf_id == 0xEu && scr_off >= scr_size) {
            scr_off = 0u;
        }
        uint32_t total = count * item;
        uint32_t done = 0u; /* bytes */
        while (done < total) {
            uint32_t chunk = total - done;
            if (chunk > sizeof(io)) {
                chunk = (uint32_t)sizeof(io);
            }
            if (buf_id == 0xEu) {
                uint32_t until_wrap = scr_size - scr_off;
                if (chunk > until_wrap) {
                    chunk = until_wrap;
                }
            }
            /* keep whole items in each piece (an item split by the wrap point is
             * handled by the byte loop below through the item buffer) */
            uint32_t scr_addr = scr_base + (buf_id == 0xEu ? scr_off : scr_off + done);
            if (to_scratch) {
                for (uint32_t b = 0u; b < chunk; b++) {
                    uint32_t byte_i = done + b;
                    uint32_t ai = byte_i / item;
                    uint32_t sh = byte_i % item;
                    uint32_t a = addr + ai;
                    uint32_t v = y_space ? (a < m->yram_size ? (m->yram[a] & DSP56_MASK24) : 0u)
                                         : dsp_mem_read_x(m, a);
                    uint32_t raw = (item == 2u) ? ((v >> 8) & 0xFFFFu) : v;
                    io[b] = (uint8_t)((raw >> (8u * sh)) & 0xFFu);
                }
                m->scratch_rw(m->scratch_opaque, io, scr_addr, chunk, true);
            } else {
                m->scratch_rw(m->scratch_opaque, io, scr_addr, chunk, false);
                for (uint32_t b = 0u; b < chunk; b++) {
                    uint32_t byte_i = done + b;
                    uint32_t ai = byte_i / item;
                    uint32_t sh = byte_i % item;
                    uint32_t a = addr + ai;
                    /* assemble the item in place: read-modify-write one byte lane */
                    uint32_t cur = y_space ? (a < m->yram_size ? m->yram[a] : 0u)
                                           : dsp_mem_read_x(m, a);
                    uint32_t rawcur = (item == 2u) ? ((cur >> 8) & 0xFFFFu) : cur;
                    if (sh == 0u) {
                        rawcur = 0u; /* first byte of a new item */
                    }
                    rawcur |= (uint32_t)io[b] << (8u * sh);
                    uint32_t v = (item == 2u) ? ((rawcur & 0xFFFFu) << 8) : (rawcur & DSP56_MASK24);
                    if (y_space) {
                        dsp_mem_write_y(m, a, v);
                    } else {
                        dsp_mem_write_x(m, a, v);
                    }
                }
            }
            done += chunk;
            if (buf_id == 0xEu) {
                scr_off += chunk;
                if (scr_off >= scr_size) {
                    scr_off = 0u;
                }
            }
        }
        if (writeback) {
            /* the engine writes back the (circular) scratch offset; for buffer 0xF it is
             * the offset it started from, unchanged */
            dsp_mem_write_x(m, node + 4u, scr_off & DSP56_MASK24);
        }
    }
    return true;
}
