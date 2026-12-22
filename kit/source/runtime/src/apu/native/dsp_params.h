/*
 * Generic binary parameter set schema for native DSP building blocks.
 *
 * Every field below is strictly classified as either:
 *   - structure: immutable program topology, opcode-decoded constants, or counts
 *   - location:  memory address / XRAM offset / PRAM offset where live values live
 *
 * Mutable effect parameters (gains, filter coefficients, delay times, flags)
 * are NEVER stored as values here; native stages read them from live X memory
 * on each frame after SuperExec doorbell commits have been applied.
 */

#ifndef APU_NATIVE_DSP_PARAMS_H
#define APU_NATIVE_DSP_PARAMS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define DSP_PARAMS_MAGIC        0x5053444Eu /* "NDSP" little-endian */
#define DSP_PARAMS_VERSION      7u
#define DSP_PARAMS_MAX_STAGES   24u
#define DSP_PARAMS_MAX_OUTS     8u
#define DSP_PARAMS_MAX_LINES    16u
#define DSP_PARAMS_EP_CHANS     5u
#define DSP_PARAMS_EP_MAX_RANGES 4u
#define DSP_PARAMS_RING_CHANS   6u
#define DSP_PARAMS_REV_WR_RUNS  4u
#define DSP_PARAMS_REV_XF_BITS  5u
#define DSP_PARAMS_REV_MAX_WBUF 32u
#define DSP_PARAMS_REV_MAX_OPS  64u
#define DSP_PARAMS_REV_MAX_MIX  4u
#define DSP_PARAMS_REV_MAX_OUT  4u

typedef enum DspStageKind {
    DSP_STAGE_NONE        = 0,
    DSP_STAGE_SPLITTER    = 1,
    DSP_STAGE_DUAL_BIQUAD = 2,
    DSP_STAGE_COMB_DELAY  = 3,
    DSP_STAGE_MIX2TO1     = 4,
    DSP_STAGE_FDN_REVERB  = 5,
    DSP_STAGE_XTALK       = 6,
    DSP_STAGE_DECIMATOR   = 7
} DspStageKind;

typedef struct DspPramRange {
    uint32_t start; /* location: first PRAM word address */
    uint32_t count; /* structure: number of PRAM words in range */
} DspPramRange;

typedef struct DspGpCommitParams {
    uint32_t hdr_scratch_off;  /* location: byte offset of command block in GP scratch */
    uint32_t hdr_xram_base;    /* location: XRAM base where command block is mirrored */
    uint32_t hdr_words;        /* structure: number of 24-bit words in command block */
    uint32_t cmd_slot;         /* location: word index of command flags in command block */
    uint32_t pram_load_bit;    /* structure: command bit for PRAM download (fallback) */
    uint32_t commit_bit;       /* structure: command bit for XRAM parameter commit */
    uint32_t dst_xram_base;    /* location: base XRAM address added to commit dst offset */
    uint32_t dst_off_slot;     /* location: word index of dst XRAM offset in command block */
    uint32_t src_scratch_slot; /* location: word index of src scratch byte offset in block */
    uint32_t word_count_slot;  /* location: word index of transfer word count in block */
    uint32_t dma_desc_xram;    /* location: XRAM address of SuperExec commit DMA descriptor */
    uint32_t dma_desc_ctrl;    /* structure: SuperExec commit DMA control word */
    uint32_t post_dma_desc_xram; /* location: XRAM address of the SuperExec's second
                                  * post-effects DMA descriptor (0 = none) */
    uint32_t ring_dma_desc_xram; /* location: XRAM address of the SuperExec's first
                                  * post-effects DMA descriptor: the GP->EP output
                                  * ring chain (0 = none: C ring writer) */
} DspGpCommitParams;

typedef struct DspSplitterParams {
    uint32_t flags_off;     /* location: XRAM offset of stage flags word */
    uint32_t in_addr_off;   /* location: XRAM offset of input buffer pointer */
    uint32_t out_addrs_off; /* location: XRAM offset of output buffer pointer array */
    uint32_t num_outs_off;  /* location: XRAM offset of active output count */
    uint32_t gains_off;     /* location: XRAM offset of per-output gain array */
    uint32_t mix_bit;       /* structure: flags bit selecting accumulate vs overwrite */
} DspSplitterParams;

typedef struct DspDualBiquadParams {
    uint32_t flags_off;     /* location: XRAM offset of stage flags word */
    uint32_t in_addr_off;   /* location: XRAM offset of input buffer pointer */
    uint32_t out_addr_off;  /* location: XRAM offset of output buffer pointer */
    uint32_t mid_gain_off;  /* location: XRAM offset of inter-stage gain word */
    uint32_t bq1_off;       /* location: XRAM offset of first 5-word biquad coeff array */
    uint32_t bq2_off;       /* location: XRAM offset of second 5-word biquad coeff array */
    uint32_t mid_gain_init; /* structure: PRAM immediate written to mid_gain_off on init */
    uint32_t pre_shift;     /* structure: arithmetic left shift between stage 1 and mid gain */
    uint32_t stage1_scale;  /* structure: DSP56K SR scaling mode for stage 1 */
    uint32_t stage2_scale;  /* structure: DSP56K SR scaling mode for stage 2 */
    uint32_t out_scale;     /* structure: DSP56K SR scaling mode for final output */
    uint32_t mix_bit;       /* structure: flags bit selecting accumulate vs overwrite */
    uint32_t hist_ptr_off;  /* location: XRAM offset of the YRAM address of the DF1
                             * history (stage 1 x1,x2,y1,y2 then stage 2) */
    uint32_t save_off;      /* location: XRAM offset of the saved previous output sample */
} DspDualBiquadParams;

typedef struct DspCombDelayParams {
    uint32_t y_base_off;   /* location: XRAM offset of YRAM delay buffer base */
    uint32_t y_size_off;   /* location: XRAM offset of YRAM delay buffer length */
    uint32_t flags_off;    /* location: XRAM offset of stage flags word */
    uint32_t in_src_off;   /* location: XRAM offset of init input buffer pointer */
    uint32_t mod_src_off;  /* location: XRAM offset of init modulation buffer pointer */
    uint32_t out_src_off;  /* location: XRAM offset of init output buffer pointer */
    uint32_t wet_gain_off; /* location: XRAM offset of wet mix gain */
    uint32_t depth_off;    /* location: XRAM offset of modulation depth */
    uint32_t wr_off;       /* location: XRAM offset of YRAM write cursor */
    uint32_t y_end_off;    /* location: XRAM offset of YRAM end address */
    uint32_t in_ptr_off;   /* location: XRAM offset of active input buffer pointer */
    uint32_t mod_ptr_off;  /* location: XRAM offset of active mod buffer pointer */
    uint32_t out_ptr_off;  /* location: XRAM offset of active output buffer pointer */
    uint32_t mix_bit;      /* structure: flags bit selecting accumulate vs overwrite */
} DspCombDelayParams;

typedef struct DspMix2To1Params {
    uint32_t flags_off;  /* location: XRAM offset of stage flags word */
    uint32_t in_a_off;   /* location: XRAM offset of input A buffer pointer */
    uint32_t in_b_off;   /* location: XRAM offset of input B buffer pointer */
    uint32_t out_off;    /* location: XRAM offset of output buffer pointer */
    uint32_t gain_a_off; /* location: XRAM offset of input A gain */
    uint32_t gain_b_off; /* location: XRAM offset of input B gain */
    uint32_t mix_bit;    /* structure: flags bit selecting accumulate vs overwrite */
} DspMix2To1Params;

typedef struct DspXtalkParams {
    uint32_t num_pairs;      /* structure: number of stereo crosstalk pairs */
    uint32_t delay_len;      /* structure: per-channel delay length from PRAM immediate */
    uint32_t iir_a1_init;    /* structure: PRAM immediate written to iir_a1_off on init */
    uint32_t iir_b0_init;    /* structure: PRAM immediate written to iir_b0_off on init */
    uint32_t iir_a1_off;     /* location: XRAM offset of live IIR feedback coeff */
    uint32_t iir_b0_off;     /* location: XRAM offset of live IIR feedforward coeff */
    uint32_t in_addrs_off;   /* location: XRAM offset of input buffer pointer array */
    uint32_t out_addrs_off;  /* location: XRAM offset of output buffer pointer array */
    uint32_t flags_xram_off; /* location: XRAM offset of stage flags word */
    uint32_t enable_bit;     /* structure: flags bit enabling crosstalk filtering */
    uint32_t z_r_rel;        /* structure: distance from a pair's L filter state to its R state */
    uint32_t pair_dl_off[2]; /* location: XRAM offset of each pair's L delay line */
    uint32_t pair_dr_off[2]; /* location: XRAM offset of each pair's R delay line */
    uint32_t pair_z_off[2];  /* location: XRAM offset of each pair's L filter state */
    uint32_t pair_pos_off[2];/* location: XRAM offset of each pair's delay-line position */
} DspXtalkParams;

typedef struct DspDecimatorParams {
    uint32_t flags_off;      /* location: XRAM offset of stage flags word */
    uint32_t in_addr_off;    /* location: XRAM offset of input buffer pointer */
    uint32_t out_addr_off;   /* location: XRAM offset of output buffer pointer */
    uint32_t ratio_off;      /* location: XRAM offset of decimation ratio */
    uint32_t gain_xram_off;  /* location: XRAM offset of live output gain */
    uint32_t phase_off;      /* location: XRAM offset of persistent phase counter */
    uint32_t post_mul_count; /* structure: number of post-multiply adds from PRAM loop */
    uint32_t ring_bytes;     /* structure: scratch output ring length in bytes */
    uint32_t desc_off;       /* location: XRAM offset of the output DMA descriptor */
    uint32_t count_slot;     /* location: word of that descriptor holding the sample count */
} DspDecimatorParams;

typedef enum DspReverbOpKind {
    DSP_REV_OP_NOP      = 0,
    DSP_REV_OP_ADD      = 1,
    DSP_REV_OP_SUM2     = 2,
    DSP_REV_OP_SCALE    = 3,
    DSP_REV_OP_COPY     = 4,
    DSP_REV_OP_COPY_IN  = 5,
    DSP_REV_OP_LPF1     = 6,
    DSP_REV_OP_MACR_ACC = 7,
    DSP_REV_OP_FDN_MAT  = 8
} DspReverbOpKind;

typedef struct DspReverbOp {
    uint32_t kind;      /* structure: op kind decoded from PRAM helper call */
    uint32_t src_a;     /* structure: source work-buffer index A */
    uint32_t src_b;     /* structure: source work-buffer index B */
    uint32_t dst;       /* structure: destination work-buffer index */
    uint32_t param_off; /* location: XRAM offset of live gain/LPF/matrix parameter */
} DspReverbOp;

typedef struct DspReverbMixPair {
    uint32_t gain_off;    /* location: XRAM offset of live ER gain pair */
    uint32_t er_buf;      /* structure: early-reflection work-buffer index */
    uint32_t fdn_buf;     /* structure: FDN work-buffer index */
    uint32_t refl_buf;    /* structure: late-reflection work-buffer index */
    uint32_t dst_buf_4ch; /* structure: 4-channel output work-buffer index */
    uint32_t dst_buf_2ch; /* structure: 2-channel output work-buffer index */
} DspReverbMixPair;

typedef struct DspReverbOutRoute {
    uint32_t src_buf;     /* structure: 16-sample source work-buffer index */
    uint32_t up_buf;      /* structure: 32-sample upsample scratch work-buffer index */
    uint32_t out_ptr_off; /* location: XRAM offset of live output mixbin pointer */
} DspReverbOutRoute;

typedef struct DspReverbWrBufRun {
    uint32_t xram_off; /* location: XRAM offset of starting buffer pointer */
    uint32_t count;    /* structure: number of consecutive write descriptors */
    uint32_t step;     /* structure: buffer address increment per descriptor */
} DspReverbWrBufRun;

typedef struct DspFdnReverbParams {
    /* PRAM-decoded fixed algorithm constants (structure) */
    uint32_t ramp_frames;         /* structure: ramp duration in frames (PRAM immediate) */
    uint32_t ramp_factor;         /* structure: exponential ramp factor (PRAM immediate) */
    uint32_t out_shift;           /* structure: output ASL shift count (PRAM immediate) */
    uint32_t input_scale;         /* structure: input scale factor (PRAM immediate) */
    uint32_t elliptic_bypass;     /* structure: 1 if elliptic filter subroutine returns early */
    uint32_t elliptic_coeffs[10]; /* structure: PRAM immediate coeffs written on init */
    uint32_t flags_xram_off;      /* location: XRAM offset of stage flags word */
    uint32_t ramp_trigger_bit;    /* structure: flags bit triggering parameter ramp/xfade */
    uint32_t input_lpf_off;       /* location: XRAM offset of input 1-pole LPF state/coeffs */
    uint32_t fdn_count;           /* structure: FDN channel dimension (PRAM loop count) */

    /* XRAM layout offsets (location) & init geometry (structure) */
    uint32_t scratch_base_off;  /* location: XRAM offset of scratch delay base address */
    uint32_t in_ptr_off;        /* location: XRAM offset of live input buffer pointer */
    uint32_t out_ptr_off;       /* location: XRAM offset of first output pointer */
    uint32_t out_ch_off;        /* location: XRAM offset of live output channel count */
    uint32_t work_buf_off;      /* location: XRAM offset of work-buffer pointer table */
    uint32_t work_buf_count;    /* structure: number of work buffers */
    uint32_t work_buf_stride;   /* structure: words per work buffer */
    uint32_t line_tbl_off;      /* location: XRAM offset of scratch delay-line table */
    uint32_t line_tbl_count;    /* structure: number of delay lines in table */
    uint32_t elliptic_xram_off; /* location: XRAM offset where elliptic coeffs are stored */

    /* DMA descriptor chain layout (location) & init runs (structure) */
    uint32_t desc_stride;          /* structure: XRAM words per DMA descriptor */
    uint32_t desc_words;           /* structure: sample words per DMA transfer */
    uint32_t wr_desc_off;          /* location: XRAM offset of write descriptor chain */
    uint32_t wr_desc_ctrl;         /* structure: write descriptor control word */
    uint32_t wr_desc_count;        /* structure: number of write descriptors */
    uint32_t rd_desc_off;          /* location: XRAM offset of read descriptor chain */
    uint32_t rd_desc_ctrl;         /* structure: read descriptor control word */
    uint32_t rd_desc_count;        /* structure: number of read descriptors */
    uint32_t wr_dsp_ptr_off;       /* location: XRAM offset of first write DSP ptr field */
    uint32_t rd_dsp_ptr_off;       /* location: XRAM offset of first read DSP ptr field */
    uint32_t wr_buf_run_count;     /* structure: number of write buffer assignment runs */
    DspReverbWrBufRun wr_buf_runs[DSP_PARAMS_REV_WR_RUNS]; /* location+structure */
    uint32_t rd_bind_shared_count; /* structure: read descs sharing first delay line */
    uint32_t rd_bind_pair_lines;   /* structure: delay lines with paired read taps */
    uint32_t rd_bind_pair_taps;    /* structure: read taps per paired delay line */
    uint32_t rd_bind_tail_count;   /* structure: 1-to-1 tail read descriptors */

    /* Static & dynamic tap binding layout (location + structure counts) */
    uint32_t st_er0_tbl_off; /* location */
    uint32_t st_er0_wr_off;  /* location */
    uint32_t st_er0_rd_off;  /* location */
    uint32_t st_er0_count;   /* structure */

    uint32_t st_er1_tbl_off;  /* location */
    uint32_t st_er1_wr_off;   /* location */
    uint32_t st_er1_rd_off;   /* location */
    uint32_t st_er1_base_off; /* location */
    uint32_t st_er1_count;    /* structure */

    uint32_t st_diff_tbl_off; /* location */
    uint32_t st_diff_wr_off;  /* location */
    uint32_t st_diff_rd_off;  /* location */
    uint32_t st_diff_count;   /* structure */

    uint32_t st_stereo_wr_off;    /* location */
    uint32_t st_stereo_rd_off;    /* location */
    uint32_t st_stereo_delay_off; /* location */
    uint32_t st_stereo_count;     /* structure */

    uint32_t dyn0_tbl_off;       /* location */
    uint32_t dyn0_wr_off;        /* location */
    uint32_t dyn0_rd_off;        /* location */
    uint32_t dyn0_lines;         /* structure */
    uint32_t dyn0_taps_per_line; /* structure */

    uint32_t dyn1_tbl_off; /* location */
    uint32_t dyn1_wr_off;  /* location */
    uint32_t dyn1_rd_off;  /* location */
    uint32_t dyn1_count;   /* structure */

    /* Ramp smoother & tap crossfader layout (location + PRAM structure constants) */
    uint32_t ramp_tgt_off;  /* location */
    uint32_t ramp_cur_off;  /* location */
    uint32_t ramp_count;    /* structure */
    uint32_t ramp_step_off; /* location */

    uint32_t xfade_mask_off;                 /* location */
    uint32_t xfade_phase_off;                /* location */
    uint32_t xfade_step_off;                 /* location */
    uint32_t xfade_gain_off;                 /* location */
    uint32_t xfade_rd_off;                   /* location */
    uint32_t xfade_wr_off;                   /* location */
    uint32_t xfade_wr_inc_off;               /* location */
    uint32_t xfade_tbl_off;                  /* location */
    uint32_t xfade_phase_mid;                /* structure: PRAM immediate */
    uint32_t xfade_phase_end;                /* structure: PRAM immediate */
    uint32_t xfade_fade_out_step;            /* structure: PRAM immediate */
    uint32_t xfade_fade_in_step;             /* structure: PRAM immediate */
    uint32_t xfade_init_gain;                /* structure: PRAM immediate */
    uint32_t xfade_bits[DSP_PARAMS_REV_XF_BITS]; /* structure: PRAM bit indices */
    uint32_t xfade_er1_tmp_off;              /* location */
    uint32_t xfade_stereo_tmp_off;           /* location */

    /* Output mix gain offsets (location) & decoded routing op list (structure) */
    uint32_t mix_gain_y0_off; /* location */
    uint32_t mix_gain_y1_off; /* location */
    uint32_t op_count;        /* structure */
    DspReverbOp ops[DSP_PARAMS_REV_MAX_OPS]; /* structure + location */
    uint32_t mix_pair_count;  /* structure */
    DspReverbMixPair mix_pairs[DSP_PARAMS_REV_MAX_MIX]; /* structure + location */
    uint32_t out_route_count; /* structure */
    uint32_t out_2ch_start;   /* structure */
    DspReverbOutRoute out_routes[DSP_PARAMS_REV_MAX_OUT]; /* structure + location */
} DspFdnReverbParams;

typedef struct DspGpStage {
    uint32_t kind;         /* structure: DspStageKind */
    uint32_t xram_base;    /* location: stage XRAM state base address */
    uint32_t yram_base;    /* location: stage YRAM base address (fallback if XRAM uninit) */
    uint32_t scratch_base; /* location: stage GP scratch byte offset */
    uint32_t scratch_size; /* structure: stage GP scratch allocation in bytes */
    union {
        DspSplitterParams   splitter;
        DspDualBiquadParams dual_biquad;
        DspCombDelayParams  comb_delay;
        DspMix2To1Params    mix2to1;
        DspXtalkParams      xtalk;
        DspDecimatorParams  decimator;
        DspFdnReverbParams  fdn_reverb;
    } u;
} DspGpStage;

typedef struct DspEpParams {
    uint32_t valid;                                /* structure: 1 if EP block present */
    uint32_t stereo_l_coeffs[DSP_PARAMS_EP_CHANS]; /* structure: overlay PRAM immediates */
    uint32_t stereo_r_coeffs[DSP_PARAMS_EP_CHANS]; /* structure: overlay PRAM immediates */
    uint32_t mono_coeffs[DSP_PARAMS_EP_CHANS];     /* structure: overlay PRAM immediates */
    uint32_t config_xram_base;                     /* location: EP config XRAM base */
    uint32_t config_pl_idx;                        /* location: Pro Logic enable word idx */
    uint32_t config_ac3_idx;                       /* location: AC-3 enable word idx */
    uint32_t config_mode_idx;                      /* location: output mode word idx */
    uint32_t config_prescale_idx;                  /* location: prescale enable word idx */
    uint32_t config_prescale_gain_idx;             /* location: prescale gain word idx */
    uint32_t peak_rms_pram_base;                   /* location: PRAM meter output base */
    uint32_t pingpong_pram_addr;                   /* location: PRAM ring pingpong word */
    uint32_t ring_toc_pram_addr;                   /* location: PRAM ring TOC base word */
    uint32_t out_xram_l;                           /* location: EP XRAM left output buf */
    uint32_t out_xram_r;                           /* location: EP XRAM right output buf */
    uint32_t frame_counter_pram_addr;              /* location: PRAM EP frame counter */
    uint32_t hash_range_count;                     /* structure: immutable PRAM range count */
    DspPramRange hash_ranges[DSP_PARAMS_EP_MAX_RANGES]; /* location+structure: EP hash ranges */
} DspEpParams;

typedef struct DspParamSet {
    uint32_t magic;            /* structure: DSP_PARAMS_MAGIC */
    uint32_t version;          /* structure: DSP_PARAMS_VERSION */
    uint64_t gp_pram_fnv1a;    /* structure: expected GP PRAM 64-bit FNV-1a hash */
    uint64_t ep_pram_fnv1a;    /* structure: expected EP immutable-code FNV-1a hash */
    uint8_t  gp_sha256[32];    /* structure: source GP FX image SHA-256 */
    uint8_t  ep_sha256[32];    /* structure: source EP image SHA-256 */

    uint32_t gp_num_stages;                        /* structure: active stage count */
    uint32_t gp_ring_base_addr;                    /* location: GP->EP scratch ring base */
    uint32_t gp_ring_stride_bytes;                 /* structure: bytes per ring channel */
    uint32_t gp_ring_mixbins[DSP_PARAMS_RING_CHANS]; /* location: mixbin index per ring ch */
    DspGpCommitParams gp_commit;                   /* location+structure: SuperExec commit */

    DspGpStage stages[DSP_PARAMS_MAX_STAGES];
    DspEpParams ep;
} DspParamSet;

bool dsp_params_load_buffer(DspParamSet *out, const uint8_t *buf, size_t len);
bool dsp_params_load_file(DspParamSet *out, const char *path);
bool dsp_params_validate(const DspParamSet *ps);

#endif /* APU_NATIVE_DSP_PARAMS_H */
