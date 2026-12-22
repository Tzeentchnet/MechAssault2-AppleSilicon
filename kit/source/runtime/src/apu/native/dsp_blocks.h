/*
 * Generic parameterised GP DSP building blocks.
 *
 * Every coefficient, gain, memory offset, and delay length is supplied
 * via DspGpStage / DspParamSet; no program-specific constants live here.
 */

#ifndef APU_NATIVE_DSP_BLOCKS_H
#define APU_NATIVE_DSP_BLOCKS_H

#include "dsp56k_arith.h"
#include "dsp_params.h"

#define DSP_NATIVE_FRAME_SAMPLES 32u

typedef void (*dsp_scratch_rw_fn)(void *opaque, uint8_t *ptr,
                                  uint32_t addr, size_t len, bool write);

typedef struct DspMemView {
    uint32_t *xram;
    uint32_t  xram_size;
    uint32_t *yram;
    uint32_t  yram_size;
    uint32_t *mixbuf;
    uint32_t  mixbuf_size;
    dsp_scratch_rw_fn scratch_rw;
    void             *scratch_opaque;
} DspMemView;

typedef struct DspDecimState {
    uint32_t phase;
    uint32_t ring_pos;
    bool     fault;    /* its DMA descriptor had a form the DMA runner refuses */
} DspDecimState;

typedef struct DspCombState {
    uint16_t cursor;
    bool     initialized;
} DspCombState;

typedef struct DspXtalkState {
    uint32_t delay_l[2][64];
    uint32_t delay_r[2][64];
    uint32_t pos[2];
    uint32_t iir_l[2];
    uint32_t iir_r[2];
} DspXtalkState;

typedef struct DspDualBiquadState {
    uint32_t x1_z1, x1_z2, y1_z1, y1_z2;
    uint32_t x2_z1, x2_z2, y2_z1, y2_z2;
} DspDualBiquadState;

static inline uint32_t dsp_mem_read_x(const DspMemView *m, uint32_t addr)
{
    if (addr >= 0x1400u && addr < 0x1400u + m->mixbuf_size) {
        return m->mixbuf[addr - 0x1400u] & DSP56_MASK24;
    }
    if (addr >= 0x0C00u && addr < 0x0C00u + m->mixbuf_size) {
        return m->mixbuf[addr - 0x0C00u] & DSP56_MASK24;
    }
    if (addr < m->xram_size) {
        return m->xram[addr] & DSP56_MASK24;
    }
    return 0u;
}

static inline void dsp_mem_write_x(DspMemView *m, uint32_t addr, uint32_t val)
{
    uint32_t w = val & DSP56_MASK24;
    if (addr >= 0x1400u && addr < 0x1400u + m->mixbuf_size) {
        m->mixbuf[addr - 0x1400u] = w;
        return;
    }
    if (addr >= 0x0C00u && addr < 0x0C00u + m->mixbuf_size) {
        m->mixbuf[addr - 0x0C00u] = w;
        return;
    }
    if (addr < m->xram_size) {
        m->xram[addr] = w;
    }
}

static inline uint32_t dsp_mem_read_y(const DspMemView *m, uint32_t addr)
{
    if (addr < m->yram_size) {
        return m->yram[addr] & DSP56_MASK24;
    }
    return 0u;
}

static inline void dsp_mem_write_y(DspMemView *m, uint32_t addr, uint32_t val)
{
    if (addr < m->yram_size) {
        m->yram[addr] = val & DSP56_MASK24;
    }
}

/* Run a DSP DMA descriptor chain from X memory the way the DSP DMA engine does
 * (bounds-checked; at most max_nodes nodes). False if a node has a form the
 * GP programs do not use, or the cap is hit. */
bool dsp_dma_run_chain(DspMemView *m, uint32_t head, uint32_t max_nodes);

void dsp_block_splitter(DspMemView *mem, const DspGpStage *st, uint32_t nsamples);
void dsp_block_mix2to1(DspMemView *mem, const DspGpStage *st, uint32_t nsamples);
void dsp_block_dual_biquad(DspMemView *mem, const DspGpStage *st,
                           DspDualBiquadState *state, uint32_t nsamples);
void dsp_block_comb_delay(DspMemView *mem, const DspGpStage *st,
                          DspCombState *state, uint32_t nsamples);
void dsp_block_xtalk(DspMemView *mem, const DspGpStage *st,
                     DspXtalkState *state, uint32_t nsamples);
void dsp_block_decimator(DspMemView *mem, const DspGpStage *st,
                         DspDecimState *state, uint32_t nsamples);

#endif /* APU_NATIVE_DSP_BLOCKS_H */
