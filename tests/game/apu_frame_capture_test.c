/*
 * Unit test for APUC v1 per-frame audio DSP capture format (apu_frame_capture.h).
 * Verifies struct sizes, header encoding, snapshot, memory delta, GP frame,
 * and EP frame serialization and round-trip parsing on synthetic data.
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apu/apu_frame_capture.h"

static void test_struct_sizes(void)
{
    assert(sizeof(ApucFileHeader) == 64);
    assert(sizeof(ApucRecordHeader) == 16);
    assert(sizeof(ApucSnapshotHeader) == 56);
    assert(sizeof(ApucMemDeltaHeader) == 16);
    assert(sizeof(ApucMemDeltaEntry) == 8);
    assert(sizeof(ApucGpFrame) == 13080);
    assert(sizeof(ApucEpFrame) == 11440);
}

static void test_fnv1a64(void)
{
    uint32_t words[4] = { 0xFF123456u, 0x00000001u, 0xAAABCDEFu, 0x00000000u };
    uint32_t masked[4] = { 0x00123456u, 0x00000001u, 0x00ABCDEFu, 0x00000000u };
    uint64_t h1 = apuc_fnv1a64_words24(words, 4);
    uint64_t h2 = apuc_fnv1a64_words24(masked, 4);
    assert(h1 == h2);
    assert(h1 != 0);
}

static void test_roundtrip(void)
{
    const char *path = "apuc_test_capture.bin";
    FILE *f = fopen(path, "wb");
    assert(f != NULL);

    ApucFileHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = APUC_MAGIC;
    hdr.version = APUC_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = APUC_FLAG_HEADROOM_ON | APUC_FLAG_GP_ENABLED | APUC_FLAG_EP_ENABLED;
    hdr.sample_rate = 48000;
    hdr.samples_per_frame = 32;
    hdr.num_mixbins = 32;
    hdr.ep_frame_div = 8;
    hdr.headroom_gain_f32 = apuc_f32_bits(0.25f);
    hdr.gp_pram_hash = 0x1122334455667788ULL;
    hdr.ep_pram_hash = 0x8877665544332211ULL;
    hdr.start_frame = 128;
    assert(apuc_write_file_header(f, &hdr));

    /* Snapshot record */
    uint32_t xram[4] = { 1, 2, 3, 4 };
    uint32_t yram[2] = { 5, 6 };
    uint32_t pram[4] = { 0x10, 0x20, 0x30, 0x40 };
    uint32_t regs[4] = { 0xAA, 0xBB, 0xCC, 0xDD };
    uint8_t scratch[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    ApucSnapshotHeader sh;
    memset(&sh, 0, sizeof(sh));
    sh.target = APUC_TARGET_GP;
    sh.xram_words = 4;
    sh.yram_words = 2;
    sh.pram_words = 4;
    sh.scratch_bytes = 8;
    sh.reg_count = 4;
    sh.pc = 0x0042;
    sh.dma_regs[0] = 0x11;
    sh.dma_regs[1] = 0x22;
    sh.dma_regs[2] = 0x33;
    sh.dma_regs[3] = 0x44;
    sh.pram_hash = apuc_fnv1a64_words24(pram, 4);
    assert(apuc_write_snapshot(f, 128, &sh, xram, yram, pram, regs, scratch));

    /* Memory delta record */
    ApucMemDeltaEntry deltas[2] = { { 0x01D6, 0x123456u }, { 0x0400, 0x7645A1u } };
    assert(apuc_write_mem_delta(f, 128, APUC_TARGET_GP, APUC_SPACE_XRAM, deltas, 2));

    /* GP frame record */
    ApucGpFrame gp;
    memset(&gp, 0, sizeof(gp));
    gp.gp_cycles = 42516;
    gp.flags = APUC_GP_FLAG_HEADROOM_ON | APUC_GP_FLAG_HAS_Q23_IN | APUC_GP_FLAG_HAS_ALL_BINS;
    gp.sectl = 0x00000008u;
    gp.fectl = 0x00000000u;
    gp.pram_hash = sh.pram_hash;
    gp.mixbins_in_f32[0][0] = 0.5f;
    gp.mixbins_in_q23[0][0] = 0x100000u;
    gp.mixbins_out_q23[0][0] = 0x0FFFFFu;
    gp.gp_ring_out_q23[0][0] = 0x0FFFFFu;
    assert(apuc_write_record(f, APUC_REC_GP_FRAME, 128, &gp, (uint32_t)sizeof(gp)));

    /* EP frame record */
    ApucEpFrame ep;
    memset(&ep, 0, sizeof(ep));
    ep.ep_cycles = 15888;
    ep.flags = APUC_EP_FLAG_HEADROOM_ON | APUC_EP_FLAG_24BIT_EXACT | APUC_EP_FLAG_HAS_IN_RING;
    ep.pram_hash = hdr.ep_pram_hash;
    ep.ep_config[3] = 2;
    ep.ep_in_q23[0][0] = 0x0FFFFFu;
    ep.ep_out_q23[0][0] = 0x0FFFFFu;
    ep.ep_out_q23[0][1] = 0x080000u;
    ep.ep_meters_pram[0] = 0x0FFFFFu;
    ep.ep_out_post_f32[0][0] = 0.5f;
    ep.ep_out_i16[0][0] = 16384;
    assert(apuc_write_record(f, APUC_REC_EP_FRAME, 128, &ep, (uint32_t)sizeof(ep)));

    fclose(f);

    /* Read back and verify every record */
    f = fopen(path, "rb");
    assert(f != NULL);

    ApucFileHeader rhdr;
    assert(fread(&rhdr, 1, sizeof(rhdr), f) == sizeof(rhdr));
    assert(memcmp(&rhdr, &hdr, sizeof(hdr)) == 0);

    ApucRecordHeader rec;
    /* 1. Snapshot */
    assert(fread(&rec, 1, sizeof(rec), f) == sizeof(rec));
    assert(rec.type == APUC_REC_SNAPSHOT);
    assert(rec.frame_index == 128);
    assert(rec.payload_size == sizeof(ApucSnapshotHeader) + 4*4 + 2*4 + 4*4 + 4*4 + 8);
    ApucSnapshotHeader rsh;
    assert(fread(&rsh, 1, sizeof(rsh), f) == sizeof(rsh));
    assert(memcmp(&rsh, &sh, sizeof(sh)) == 0);
    assert(fseek(f, (long)(rec.payload_size - sizeof(rsh)), SEEK_CUR) == 0);

    /* 2. Delta */
    assert(fread(&rec, 1, sizeof(rec), f) == sizeof(rec));
    assert(rec.type == APUC_REC_MEM_DELTA);
    assert(rec.payload_size == sizeof(ApucMemDeltaHeader) + 2 * sizeof(ApucMemDeltaEntry));
    ApucMemDeltaHeader rdh;
    ApucMemDeltaEntry rde[2];
    assert(fread(&rdh, 1, sizeof(rdh), f) == sizeof(rdh));
    assert(rdh.target == APUC_TARGET_GP && rdh.space == APUC_SPACE_XRAM && rdh.count == 2);
    assert(fread(rde, sizeof(ApucMemDeltaEntry), 2, f) == 2);
    assert(rde[0].offset == 0x01D6 && rde[0].value == 0x123456u);
    assert(rde[1].offset == 0x0400 && rde[1].value == 0x7645A1u);

    /* 3. GP frame */
    assert(fread(&rec, 1, sizeof(rec), f) == sizeof(rec));
    assert(rec.type == APUC_REC_GP_FRAME);
    assert(rec.payload_size == sizeof(ApucGpFrame));
    ApucGpFrame rgp;
    assert(fread(&rgp, 1, sizeof(rgp), f) == sizeof(rgp));
    assert(memcmp(&rgp, &gp, sizeof(gp)) == 0);

    /* 4. EP frame */
    assert(fread(&rec, 1, sizeof(rec), f) == sizeof(rec));
    assert(rec.type == APUC_REC_EP_FRAME);
    assert(rec.payload_size == sizeof(ApucEpFrame));
    ApucEpFrame rep;
    assert(fread(&rep, 1, sizeof(rep), f) == sizeof(rep));
    assert(memcmp(&rep, &ep, sizeof(ep)) == 0);

    /* EOF */
    assert(fread(&rec, 1, 1, f) == 0);
    fclose(f);
    remove(path);
}

int main(void)
{
    test_struct_sizes();
    test_fnv1a64();
    test_roundtrip();
    printf("apu_frame_capture_test: all checks passed\n");
    return 0;
}
