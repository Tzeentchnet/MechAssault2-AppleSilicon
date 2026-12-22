/*
 * MCPX APU per-frame binary capture format (APUC v1)
 *
 * Self-contained, little-endian, tagged-record format for capturing GP/EP DSP
 * inputs, outputs, persistent memory snapshots, and per-frame host/guest
 * memory deltas. Off by default; used for offline DSP verification.
 */
#ifndef APU_FRAME_CAPTURE_H
#define APU_FRAME_CAPTURE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define APUC_MAGIC   0x43555041u /* "APUC" */
#define APUC_VERSION 1u

/* File header flags */
#define APUC_FLAG_HEADROOM_ON    (1u << 0)
#define APUC_FLAG_BUS_LIMITER_ON (1u << 1)
#define APUC_FLAG_GP_ENABLED     (1u << 2)
#define APUC_FLAG_EP_ENABLED     (1u << 3)

/* GP frame flags */
#define APUC_GP_FLAG_HEADROOM_ON    (1u << 0)
#define APUC_GP_FLAG_BUS_LIMITER_ON (1u << 1)
#define APUC_GP_FLAG_HAS_Q23_IN     (1u << 2)
#define APUC_GP_FLAG_HAS_ALL_BINS   (1u << 3)

/* EP frame flags */
#define APUC_EP_FLAG_HEADROOM_ON    (1u << 0)
#define APUC_EP_FLAG_24BIT_EXACT    (1u << 1)
#define APUC_EP_FLAG_HAS_IN_RING    (1u << 2)

typedef enum ApucRecordType {
    APUC_REC_SNAPSHOT  = 1,
    APUC_REC_MEM_DELTA = 2,
    APUC_REC_GP_FRAME  = 3,
    APUC_REC_EP_FRAME  = 4
} ApucRecordType;

typedef enum ApucTarget {
    APUC_TARGET_GP = 0,
    APUC_TARGET_EP = 1
} ApucTarget;

typedef enum ApucSpace {
    APUC_SPACE_XRAM    = 0,
    APUC_SPACE_YRAM    = 1,
    APUC_SPACE_PRAM    = 2,
    APUC_SPACE_SCRATCH = 3
} ApucSpace;

typedef struct ApucFileHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t flags;
    uint32_t sample_rate;
    uint32_t samples_per_frame;
    uint32_t num_mixbins;
    uint32_t ep_frame_div;
    uint32_t headroom_gain_f32;
    uint64_t gp_pram_hash;
    uint64_t ep_pram_hash;
    uint64_t start_frame;
    uint64_t reserved;
} ApucFileHeader;

typedef struct ApucRecordHeader {
    uint32_t type;
    uint32_t payload_size;
    uint64_t frame_index;
} ApucRecordHeader;

typedef struct ApucSnapshotHeader {
    uint32_t target;
    uint32_t xram_words;
    uint32_t yram_words;
    uint32_t pram_words;
    uint32_t scratch_bytes;
    uint32_t reg_count;
    uint32_t pc;
    uint32_t reserved;
    uint32_t dma_regs[4];
    uint64_t pram_hash;
} ApucSnapshotHeader;

typedef struct ApucMemDeltaHeader {
    uint32_t target;
    uint32_t space;
    uint32_t count;
    uint32_t reserved;
} ApucMemDeltaHeader;

typedef struct ApucMemDeltaEntry {
    uint32_t offset;
    uint32_t value;
} ApucMemDeltaEntry;

typedef struct ApucGpFrame {
    uint32_t gp_cycles;
    uint32_t flags;
    uint32_t sectl;
    uint32_t fectl;
    uint64_t pram_hash;
    float    mixbins_in_f32[32][32];
    uint32_t mixbins_in_q23[32][32];
    uint32_t mixbins_out_q23[32][32];
    uint32_t gp_ring_out_q23[6][32];
} ApucGpFrame;

typedef struct ApucEpFrame {
    uint32_t ep_cycles;
    uint32_t flags;
    uint64_t pram_hash;
    uint32_t ep_config[24];
    uint32_t ep_in_q23[6][256];
    uint32_t ep_out_q23[256][2];
    uint32_t ep_meters_pram[16];
    float    ep_out_post_f32[256][2];
    int16_t  ep_out_i16[256][2];
} ApucEpFrame;

static inline uint64_t apuc_fnv1a64_words24(const uint32_t *words, size_t count)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < count; i++) {
        uint32_t w = words[i] & 0x00FFFFFFu;
        h = (h ^ (uint64_t)w) * 1099511628211ULL;
    }
    return h;
}

static inline uint32_t apuc_f32_bits(float v)
{
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static inline int apuc_write_file_header(FILE *f, const ApucFileHeader *hdr)
{
    if (!f || !hdr) return 0;
    return fwrite(hdr, 1, sizeof(*hdr), f) == sizeof(*hdr);
}

static inline int apuc_write_record(FILE *f, uint32_t type, uint64_t frame_index,
                                    const void *payload, uint32_t payload_size)
{
    ApucRecordHeader rh;
    if (!f) return 0;
    rh.type = type;
    rh.payload_size = payload_size;
    rh.frame_index = frame_index;
    if (fwrite(&rh, 1, sizeof(rh), f) != sizeof(rh)) return 0;
    if (payload_size > 0 && payload) {
        if (fwrite(payload, 1, payload_size, f) != payload_size) return 0;
    }
    return 1;
}

static inline int apuc_write_snapshot(FILE *f, uint64_t frame_index,
                                      const ApucSnapshotHeader *sh,
                                      const uint32_t *xram,
                                      const uint32_t *yram,
                                      const uint32_t *pram,
                                      const uint32_t *regs,
                                      const uint8_t *scratch)
{
    ApucRecordHeader rh;
    uint32_t payload_size;
    if (!f || !sh) return 0;
    payload_size = (uint32_t)sizeof(*sh)
        + sh->xram_words * 4u
        + sh->yram_words * 4u
        + sh->pram_words * 4u
        + sh->reg_count * 4u
        + sh->scratch_bytes;
    rh.type = APUC_REC_SNAPSHOT;
    rh.payload_size = payload_size;
    rh.frame_index = frame_index;
    if (fwrite(&rh, 1, sizeof(rh), f) != sizeof(rh)) return 0;
    if (fwrite(sh, 1, sizeof(*sh), f) != sizeof(*sh)) return 0;
    if (sh->xram_words && fwrite(xram, 4, sh->xram_words, f) != sh->xram_words) return 0;
    if (sh->yram_words && fwrite(yram, 4, sh->yram_words, f) != sh->yram_words) return 0;
    if (sh->pram_words && fwrite(pram, 4, sh->pram_words, f) != sh->pram_words) return 0;
    if (sh->reg_count && fwrite(regs, 4, sh->reg_count, f) != sh->reg_count) return 0;
    if (sh->scratch_bytes && scratch &&
        fwrite(scratch, 1, sh->scratch_bytes, f) != sh->scratch_bytes) return 0;
    return 1;
}

static inline int apuc_write_mem_delta(FILE *f, uint64_t frame_index,
                                       uint32_t target, uint32_t space,
                                       const ApucMemDeltaEntry *entries,
                                       uint32_t count)
{
    ApucRecordHeader rh;
    ApucMemDeltaHeader dh;
    if (!f || count == 0 || !entries) return 1;
    dh.target = target;
    dh.space = space;
    dh.count = count;
    dh.reserved = 0;
    rh.type = APUC_REC_MEM_DELTA;
    rh.payload_size = (uint32_t)sizeof(dh) + count * (uint32_t)sizeof(ApucMemDeltaEntry);
    rh.frame_index = frame_index;
    if (fwrite(&rh, 1, sizeof(rh), f) != sizeof(rh)) return 0;
    if (fwrite(&dh, 1, sizeof(dh), f) != sizeof(dh)) return 0;
    if (fwrite(entries, sizeof(ApucMemDeltaEntry), count, f) != count) return 0;
    return 1;
}

#endif /* APU_FRAME_CAPTURE_H */
