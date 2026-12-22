"""Unit tests for kit/installer/dsp_extract.py.

Usage:
    py -3.13 -m unittest tests/installer/test_dsp_extract.py
"""
from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "kit" / "installer"))

import isolate  # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
import dsp_extract


class TestDspExtract(unittest.TestCase):
    def test_unknown_hash_skips_cleanly(self) -> None:
        blob = dsp_extract.build_ndsp_blob(
            superexec=b"\x00" * 1484,
            fx_raw=b"\x00" * 21100,
            dolby_raw=b"\x00" * 29036,
            cipher_seed=0x0102030405060708,
        )
        self.assertIsNone(blob)

    def test_cli_missing_files_skips_with_exit_zero(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "out.ndsp"
            rc = dsp_extract.main(["--game-dir", td, "--out", str(out)])
            self.assertEqual(rc, 0)
            self.assertFalse(out.exists())

    def test_fnv1a_pram_deterministic(self) -> None:
        h1 = dsp_extract.fnv1a_pram([0] * 4096)
        h2 = dsp_extract.fnv1a_pram([])
        self.assertEqual(h1, h2)
        h3 = dsp_extract.fnv1a_pram([1])
        self.assertNotEqual(h1, h3)

    def test_lfsr_roundtrip_properties(self) -> None:
        lfsr = dsp_extract.StreamLfsr64(0x123456789ABCDEF0)
        iv1 = lfsr.derive_iv()
        iv2 = lfsr.derive_iv()
        self.assertEqual(len(iv1), 8)
        self.assertEqual(iv1, iv2)

    def test_dsp56_instruction_decoders(self) -> None:
        self.assertEqual(dsp_extract._dsp56_short_off(0x020594), 0)
        self.assertEqual(dsp_extract._dsp56_short_off(0x021594), 4)
        self.assertEqual(dsp_extract._dsp56_short_off(0x022DDE), 11)
        self.assertEqual(dsp_extract._dsp56_short_off(0x0265DE), 25)
        self.assertEqual(dsp_extract._dsp56_short_addr(0x448400), 4)
        self.assertEqual(dsp_extract._dsp56_lea_off(0x040561), 6)
        self.assertEqual(dsp_extract._dsp56_lea_off(0x0405F2), 15)
        self.assertEqual(dsp_extract._dsp56_imm8(0x061F90), 31)
        self.assertEqual(dsp_extract._dsp56_imm6(0x015080), 16)
        self.assertEqual(dsp_extract._dsp56_bit5(0x0CC482), 2)
        # lua (r5+aa),r0: 7-bit offset split over bits 13-11 and 7-4
        self.assertEqual(dsp_extract._dsp56_lua_off(0x040590), 9)
        self.assertEqual(dsp_extract._dsp56_lua_off(0x040D80), 24)
        self.assertEqual(dsp_extract._dsp56_lua_off(0x041D10), 49)

    def test_superexec_commit_and_ring_decode_synthetic(self) -> None:
        se = [0] * 0x100
        se[0x03] = 0x310000  # move #$00, r1 (hdr_xram_base=0)
        se[0x05] = 0x000800  # hdr_scratch_off=0x0800
        se[0x06] = 0x330600  # move #$06, r3 (hdr_words=6)
        se[0x60] = 0x448400  # move x:$04, x0 (cmd_slot=4)
        se[0x66] = 0x0A0480  # jclr #0, x:$04 (pram_load_bit=0)
        se[0x84] = 0x0A0481  # jclr #1, x:$04 (commit_bit=1)
        se[0x87] = 0x00000C  # dma_desc_xram=0x000C
        se[0x89] = 0x000080  # dst_xram_base=0x0080
        se[0x8A] = 0x448000  # dst_off_slot=0
        se[0x8D] = 0x448200  # src_scratch_slot=2
        se[0x8F] = 0x638300  # word_count_slot=3
        se[0xE2] = 0x0059E0  # dma_desc_ctrl=0x59E0
        se[0x44:0x47] = [0x56F400, 0x000025, 0x0BF080]  # move #$25,a; jsr (output ring DMA)
        se[0x48:0x4B] = [0x56F400, 0x00001E, 0x0BF080]  # move #$1e,a; jsr (post-FX DMA)
        se[0xA1] = 0x008000  # ring_base
        se[0xBC] = 0x000800  # ring_stride
        se[0xCC:0xD2] = [0x1400, 0x1440, 0x1420, 0x1480, 0x14A0, 0x1460]

        commit = dsp_extract._decode_superexec_commit(se)
        self.assertEqual(
            commit,
            (0x0800, 0, 6, 4, 0, 1, 0x0080, 0, 2, 3, 0x000C, 0x59E0, 0x001E, 0x0025),
        )
        rbase, rstride, rbins = dsp_extract._decode_superexec_ring(se)
        self.assertEqual((rbase, rstride, rbins), (0x8000, 0x800, [0, 2, 1, 4, 5, 3]))

    def test_fnv1a_pram_ranges_skips_mutable_words(self) -> None:
        p1 = [0x100 + i for i in range(64)]
        p2 = list(p1)
        p2[7] = 0xFFFFFF
        p2[40] = 0x123456
        ranges = [(0, 7), (8, 16)]
        self.assertEqual(
            dsp_extract.fnv1a_pram_ranges(p1, ranges),
            dsp_extract.fnv1a_pram_ranges(p2, ranges),
        )
        p2[10] ^= 1
        self.assertNotEqual(
            dsp_extract.fnv1a_pram_ranges(p1, ranges),
            dsp_extract.fnv1a_pram_ranges(p2, ranges),
        )

    def test_reverb_op_list_decode_synthetic(self) -> None:
        # Synthetic PRAM with tiny vec16 helpers + a short mix sequence:
        #   helper @0: copy, @5: scale, @10: add, @16: sum2, @22: macr_acc, @28: lpf1
        pw = [0] * 128
        # @0: copy (move x:(r0)+,x0; move x0,x:(r1)+; rts)
        pw[0:3] = [0x44D800, 0x445900, 0x00000C]
        # @5: scale (mpy +x1,x0,a; rts)
        pw[5:7] = [0x2000A0, 0x00000C]
        # @10: add (add x0,a; move a,x:(r1)+; rts)
        pw[10:13] = [0x200040, 0x565900, 0x00000C]
        # @16: sum2 (add x0,a; move a,x:(r2)+; rts)
        pw[16:19] = [0x200040, 0x565A00, 0x00000C]
        # @22: macr_acc (macr +x1,x0,a; rts)
        pw[22:24] = [0x2000A3, 0x00000C]
        # @28: lpf1 (mac +y1,x1,a; rts)
        pw[28:30] = [0x2000F2, 0x00000C]

        # Mix sequence starting at @40 (work_buf_off=10, work_buf_stride=16, in_ptr_off=5):
        # 1) sum2: wbuf[2] + wbuf[3] -> wbuf[4]
        # 2) scale: wbuf[4] *= base[0x50]
        # 3) dor #2: add wbuf[0] -> wbuf[1], wbuf[2]
        # 4) lpf1: wbuf[4] with base[0x60]
        # 5) copy_in: in_buf -> wbuf[0]
        seq = [
            0x0A75D0, 12,        # r0 = wbuf[2]
            0x0A75D1, 13,        # r1 = wbuf[3]
            0x0A75D2, 14,        # r2 = wbuf[4]
            0x0D1080, (16 - 46) & 0xFFFFFF,  # bsr @16 (sum2)
            0x0A75D0, 14,        # r0 = wbuf[4]
            0x0A75C4, 0x50,      # x0 = base[0x50]
            0x0D1080, (5 - 52) & 0xFFFFFF,   # bsr @5 (scale)
            0x0A75D1, 11,        # r1 = wbuf[1]
            0x060290, 5,         # dor #2, end = pc+5 (4 words in body: r0 load + bsr)
            0x0A75D0, 10,        # r0 = wbuf[0]
            0x0D1080, (10 - 60) & 0xFFFFFF,  # bsr @10 (add)
            0x0A75D0, 14,        # r0 = wbuf[4]
            0x22AE00,            # move r5, a
            0x0140C0, 0x60,      # add #0x60, a
            0x21D100,            # move a, r1
            0x0D1080, (28 - 68) & 0xFFFFFF,  # bsr @28 (lpf1)
            0x0A75D0, 5,         # r0 = in_buf
            0x0A75D1, 10,        # r1 = wbuf[0]
            0x0D1080, (0 - 74) & 0xFFFFFF,   # bsr @0 (copy_in)
        ]
        pw[40 : 40 + len(seq)] = seq

        ops = dsp_extract._decode_reverb_ops(tuple(pw), 40, 40 + len(seq), 10, 16, 5)
        self.assertEqual(
            ops,
            [
                (dsp_extract.REV_OP_SUM2, 2, 3, 4, 0),
                (dsp_extract.REV_OP_SCALE, 0, 0, 4, 0x50),
                (dsp_extract.REV_OP_ADD, 0, 0, 1, 0),
                (dsp_extract.REV_OP_ADD, 0, 0, 2, 0),
                (dsp_extract.REV_OP_LPF1, 0, 0, 4, 0x60),
                (dsp_extract.REV_OP_COPY_IN, 0, 0, 0, 0),
            ],
        )


if __name__ == "__main__":
    unittest.main()
