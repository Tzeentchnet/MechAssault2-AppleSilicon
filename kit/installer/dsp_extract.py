"""Extract native DSP parameter sets from owned Xbox disc images at install time.

Usage:
    py -3.13 kit/installer/dsp_extract.py --game-dir <dir> --out <file.ndsp>
    py -3.13 kit/installer/dsp_extract.py --xbe <ma2.xbe> --mgf <movies.mgf> --out <file.ndsp>

Reads the player's own disc images, verifies their SHA-256 digests against known
layouts, extracts every program-specific parameter by offset/pattern, and writes
a binary NDSP v3 parameter file for the native DSP building blocks.

If an image has an unknown hash, extraction is skipped cleanly (exit code 0,
no output file written) so the runtime falls back to the DSP56300 interpreter.
No program-specific coefficients, gains, delay lengths, or tables are stored here.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

try:
    from inspect_mgf import Mgf
except ImportError:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from inspect_mgf import Mgf

NDSP_MAGIC = 0x5053444E
NDSP_VERSION = 7

# Reverb graph opcodes matching DspReverbOpKind in dsp_params.h.
REV_OP_ADD = 1
REV_OP_SUM2 = 2
REV_OP_SCALE = 3
REV_OP_COPY = 4
REV_OP_COPY_IN = 5
REV_OP_LPF1 = 6
REV_OP_MACR_ACC = 7
REV_OP_FDN_MAT = 8

# Stage kinds matching kit/source/runtime/src/apu/native/dsp_params.h.
STAGE_SPLITTER = 1
STAGE_DUAL_BIQUAD = 2
STAGE_COMB_DELAY = 3
STAGE_MIX2TO1 = 4
STAGE_FDN_REVERB = 5
STAGE_XTALK = 6
STAGE_DECIMATOR = 7

# Known image SHA-256 digests (one-way identification only; no game values).
KNOWN_GP_SUPEREXEC_SHA256 = (
    "c2527379062a138b53dbaadcb3f9ac5762409ff0e38d2f320aea47f8a3ffd8e8"
)
KNOWN_GP_FX_SHA256 = (
    "7135dbadf319420c27ab96de20a5d790e106f084b37f59bba58a91bcf3e95072"
)
KNOWN_EP_DOLBY_SHA256 = (
    "f0a884e7a36c81d3f6e5254ea998ced15c326d5212f2dbc341c1afb3817c780d"
)

# Section-relative byte offsets inside the XBE (structural locations only).
DSOUND_SUPEREXEC_REL_OFF = 0x1E018
DSOUND_SUPEREXEC_LEN = 1484
DSOUND_CIPHER_HI_REL_OFF = 0x9C9F
DSOUND_CIPHER_LO_REL_OFF = 0x9CA4

DOLBY_VIRT_LEN = 0x7180
DOLBY_OV4_REL_OFF = 0x6B08
DOLBY_OV4_WORDS = 188
DOLBY_OV5_REL_OFF = 0x6DF8
DOLBY_OV5_WORDS = 201
DOLBY_CFG_REL_OFF = 0x7120
DOLBY_CFG_WORDS = 24

# Word indices inside EP overlays where downmix weights appear as immediates.
OV5_W_LR = 47
OV5_W_C = 53
OV5_W_SUR = 59
OV4_W_L = 47
OV4_W_C = 51
OV4_W_R = 55
OV4_W_LS = 59
OV4_W_RS = 63

# GP effect chain layout (stage kind per slot for the verified image).
GP_STAGE_KINDS = (
    STAGE_SPLITTER,
    STAGE_DUAL_BIQUAD,
    STAGE_DUAL_BIQUAD,
    STAGE_COMB_DELAY,
    STAGE_COMB_DELAY,
    STAGE_MIX2TO1,
    STAGE_SPLITTER,
    STAGE_FDN_REVERB,
    STAGE_XTALK,
    STAGE_DECIMATOR,
    STAGE_DECIMATOR,
    STAGE_DECIMATOR,
    STAGE_DECIMATOR,
)

# Relative PRAM word indices of immediate parameters inside specific stages.
PRAM_IDX_BIQUAD_MID_GAIN = 8
PRAM_IDX_REVERB_RAMP_FRAMES = 353
PRAM_IDX_REVERB_RAMP_FACTOR = 366
PRAM_IDX_XTALK_A1 = 8
PRAM_IDX_XTALK_B0 = 11

DSP_PRAM_SIZE = 4096


def parse_xbe_sections(xbe: bytes) -> dict[str, tuple[int, int, int, int]]:
    """Return {section_name: (va, vsz, raw_off, raw_size)} for an Xbox XBE."""
    if len(xbe) < 0x180 or xbe[:4] != b"XBEH":
        raise ValueError("Not a valid XBE image")
    base_va = struct.unpack_from("<I", xbe, 0x104)[0]
    sec_count, sec_va = struct.unpack_from("<II", xbe, 0x11C)
    sec_off = sec_va - base_va
    if sec_off < 0 or sec_off + sec_count * 56 > len(xbe):
        raise ValueError("Invalid XBE section table")
    out: dict[str, tuple[int, int, int, int]] = {}
    for i in range(sec_count):
        o = sec_off + i * 56
        _flags, va, vsz, ra, rsz, name_va = struct.unpack_from("<6I", xbe, o)
        noff = name_va - base_va
        if 0 <= noff < len(xbe):
            end = xbe.find(b"\x00", noff)
            if end < 0:
                end = min(noff + 32, len(xbe))
            name = xbe[noff:end].decode("ascii", errors="replace")
            out[name] = (va, vsz, ra, rsz)
    return out


class StreamLfsr64:
    """64-bit Fibonacci LFSR stream decryptor seeded from the host XBE."""

    def __init__(self, init_seed: int) -> None:
        self.init_seed = init_seed & 0xFFFFFFFFFFFFFFFF
        self.state = 0

    def step(self, seed: int = 0) -> int:
        s = seed if seed != 0 else self.state
        fb = ((s >> 0) ^ (s >> 2) ^ (s >> 3) ^ (s >> 63)) & 1
        self.state = ((s >> 1) | (fb << 63)) & 0xFFFFFFFFFFFFFFFF
        return self.state

    def derive_iv(self) -> bytes:
        self.step(self.init_seed)
        for _ in range(0x50):
            self.step(0)
        return struct.pack("<Q", self.state)

    def decrypt(self, key_bytes: bytes, data: bytes) -> bytes:
        iv = self.derive_iv()
        self.step(struct.unpack("<Q", iv)[0])
        out = bytearray(len(data))
        for i, b in enumerate(data):
            iv_b = iv[i & 7]
            k_b = key_bytes[i & 7]
            c = (b - ((k_b * iv_b) & 0xFF)) & 0xFF
            r = self.step(0) & 0xFF
            out[i] = iv_b ^ r ^ c
        return bytes(out)


def decrypt_fx_image(raw: bytes, init_seed: int) -> tuple[bytes, list[dict]]:
    """Decrypt per-effect PRAM segments of a DspBuilder effects image."""
    buf = bytearray(raw)
    code_words, _xram_off, xram_words = struct.unpack_from("<3I", buf, 0x804)
    xram_file_off = 0x818 + code_words * 4
    desc_off = xram_file_off + xram_words * 4
    fx_count, _total_scratch = struct.unpack_from("<2I", buf, desc_off)
    key_off = desc_off + (fx_count - 1) * 32 + 40

    lfsr = StreamLfsr64(init_seed)
    master = lfsr.derive_iv()
    dec_keys = lfsr.decrypt(master, bytes(buf[key_off : key_off + fx_count * 8]))
    buf[key_off : key_off + fx_count * 8] = dec_keys

    pram_cur = 0x818
    xram_cur = xram_file_off
    xram_addr = 0x0080
    effects = []
    for i in range(fx_count):
        e = struct.unpack_from("<8I", buf, desc_off + 8 + i * 32)
        p_bytes, x_bytes, y_bytes, scr_off, scr_bytes = e[1], e[3], e[5], e[6], e[7]
        dec = lfsr.decrypt(dec_keys[i * 8 : (i + 1) * 8], bytes(buf[pram_cur : pram_cur + p_bytes]))
        buf[pram_cur : pram_cur + p_bytes] = dec
        p_words = struct.unpack_from(f"<{p_bytes // 4}I", dec, 0)
        x_words = struct.unpack_from(f"<{x_bytes // 4}I", buf, xram_cur)
        if any((w >> 24) != 0 for w in p_words):
            raise ValueError(f"Decrypted PRAM word out of 24-bit range in slot {i}")
        effects.append(
            {
                "pram_words": p_words,
                "xram_words": x_words,
                "xram_addr": xram_addr,
                "yram_words": y_bytes // 4,
                "scratch_off": scr_off,
                "scratch_bytes": scr_bytes,
            }
        )
        pram_cur += p_bytes
        xram_cur += x_bytes
        xram_addr += x_bytes // 4

    return bytes(buf), effects


def fnv1a_pram(words: list[int]) -> int:
    """64-bit FNV-1a hash of DSP_PRAM_SIZE 24-bit words (matches runtime)."""
    h = 1469598103934665603
    for i in range(DSP_PRAM_SIZE):
        w = (words[i] if i < len(words) else 0) & 0x00FFFFFF
        h = ((h ^ w) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def fnv1a_pram_ranges(words: list[int], ranges: list[tuple[int, int]]) -> int:
    """64-bit FNV-1a hash of specific PRAM word ranges (matches runtime)."""
    h = 1469598103934665603
    for start, count in ranges:
        for i in range(count):
            idx = start + i
            w = (words[idx] if idx < len(words) else 0) & 0x00FFFFFF
            h = ((h ^ w) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def _dsp56_short_addr(word: int) -> int:
    """Decode 6-bit absolute short XRAM address from MOVE X:$aa,D."""
    return (word >> 8) & 0x3F


def _dsp56_lua_off(word: int) -> int:
    """Decode the 7-bit signed offset of LUA (Rn+aa),Rd (0000 0100 00aa aRRR aaaa dddd)."""
    v = (((word >> 11) & 0x7) << 4) | ((word >> 4) & 0xF)
    return v - 0x80 if v & 0x40 else v


def _dsp56_lea_off(word: int) -> int:
    """Decode 4-bit offset from LEA (Rn+imm),Rd (0x0405xx)."""
    return (word >> 4) & 0xF


def _decode_superexec_commit(se: list[int]) -> tuple[int, ...]:
    """Decode GP SuperExec doorbell commit copy rules from SuperExec PRAM.

    Returns 14-tuple matching DspGpCommitParams in dsp_params.h:
      (hdr_scratch_off, hdr_xram_base, hdr_words, cmd_slot,
       pram_load_bit, commit_bit, dst_xram_base, dst_off_slot,
       src_scratch_slot, word_count_slot, dma_desc_xram, dma_desc_ctrl,
       post_dma_desc_xram, ring_dma_desc_xram)

    post_dma_desc_xram is the descriptor of the SuperExec main loop's second
    DMA after the effects call ("move #desc,a" + "jsr dma_run"); 0 if the
    image does not have that instruction pair there.
    ring_dma_desc_xram is the first DMA after the effects call (the GP->EP
    output ring chain, circular, offsets written back to X memory); 0 if the
    image does not have that instruction pair there.
    """
    if len(se) <= 0xE2:
        raise ValueError("SuperExec image shorter than expected")
    hdr_xram_base = _dsp56_imm8(se[0x03])
    hdr_scratch_off = se[0x05] & 0x00FFFFFF
    hdr_words = _dsp56_imm8(se[0x06])
    cmd_slot = _dsp56_short_addr(se[0x60])
    pram_load_bit = _dsp56_bit5(se[0x66])
    commit_bit = _dsp56_bit5(se[0x84])
    dma_desc_xram = se[0x87] & 0x00FFFFFF
    dst_xram_base = se[0x89] & 0x00FFFFFF
    dst_off_slot = _dsp56_short_addr(se[0x8A])
    src_scratch_slot = _dsp56_short_addr(se[0x8D])
    word_count_slot = _dsp56_short_addr(se[0x8F])
    dma_desc_ctrl = se[0xE2] & 0x00FFFFFF
    post_dma_desc_xram = 0
    if (se[0x48] & 0x00FFFFFF) == 0x56F400 and (se[0x4A] & 0x00FFFFFF) == 0x0BF080:
        post_dma_desc_xram = se[0x49] & 0x00FFFFFF
    ring_dma_desc_xram = 0
    if (se[0x44] & 0x00FFFFFF) == 0x56F400 and (se[0x46] & 0x00FFFFFF) == 0x0BF080:
        ring_dma_desc_xram = se[0x45] & 0x00FFFFFF
    return (
        hdr_scratch_off,
        hdr_xram_base,
        hdr_words,
        cmd_slot,
        pram_load_bit,
        commit_bit,
        dst_xram_base,
        dst_off_slot,
        src_scratch_slot,
        word_count_slot,
        dma_desc_xram,
        dma_desc_ctrl,
        post_dma_desc_xram,
        ring_dma_desc_xram,
    )


def _decode_superexec_ring(se: list[int]) -> tuple[int, int, list[int]]:
    """Decode GP->EP output ring base, stride, and 6 mixbin indices from SuperExec."""
    if len(se) <= 0xD1:
        raise ValueError("SuperExec image shorter than expected")
    ring_base = se[0xA1] & 0x00FFFFFF
    ring_stride = se[0xBC] & 0x00FFFFFF
    mixbins = [((se[0xCC + i] & 0x00FFFFFF) - 0x1400) // 32 for i in range(6)]
    return ring_base, ring_stride, mixbins


def _dsp56_short_off(word: int) -> int:
    """Decode 6-bit unsigned displacement from DSP56300 MOVE X:(Rn+xxx),D."""
    return (((word >> 11) & 0x1F) << 1) | ((word >> 6) & 1)


def _dsp56_imm8(word: int) -> int:
    """Decode 8-bit immediate from bits [15:8] (DOR #imm, MOVE #imm,N/A1/A)."""
    return (word >> 8) & 0xFF


def _dsp56_imm6(word: int) -> int:
    """Decode 6-bit immediate from bits [13:8] (ADD #imm,A)."""
    return (word >> 8) & 0x3F


def _dsp56_bit5(word: int) -> int:
    """Decode 5-bit bit index from bits [4:0] (BRSET/BRCLR #bit)."""
    return word & 0x1F


def _dsp56_sext24(val: int) -> int:
    val &= 0x00FFFFFF
    return val - 0x01000000 if (val & 0x00800000) else val


def _classify_vec16_helper(pw: tuple[int, ...], target: int) -> str | None:
    """Classify a DSP56300 vec16_* subroutine by its instruction body."""
    body: list[int] = []
    pc = target
    while pc < len(pw) and len(body) < 16:
        w = pw[pc]
        body.append(w)
        if w == 0x00000C:  # rts
            break
        pc += 1
    if 0x2000A0 in body:  # mpy +x1,x0,a
        return "scale"
    if 0x2000A3 in body:  # macr +x1,x0,a
        return "macr_acc"
    if 0x2000F2 in body:  # mac +y1,x1,a
        return "lpf1"
    if 0x200040 in body:  # add x0,a
        if 0x565A00 in body:  # move a,x:(r2)+
            return "sum2"
        if 0x565900 in body:  # move a,x:(r1)+
            return "add"
    if 0x44D800 in body and 0x445900 in body:  # move x:(r0)+,x0; move x0,x:(r1)+
        return "copy"
    return None


def _decode_reverb_ops(
    pw: tuple[int, ...],
    start_pc: int,
    end_pc: int,
    work_buf_off: int,
    work_buf_stride: int,
    in_ptr_off: int,
) -> list[tuple[int, int, int, int, int]]:
    """Decode the reverb per-frame mixing graph into generic ops from PRAM.

    Symbolically tracks r0..r4, n0..n3, a, and x0 across DSP56300 instructions
    and hardware DOR loops, emitting (kind, src_a, src_b, dst, param_off).
    """
    regs: list[tuple[str, int]] = [("none", 0)] * 5
    nregs = [0] * 4
    a_off = 0
    x0_off = 0
    ops: list[tuple[int, int, int, int, int]] = []

    def advance_reg(idx: int, delta_words: int) -> None:
        kind, val = regs[idx]
        if kind == "wbuf":
            regs[idx] = ("wbuf", val + (delta_words // work_buf_stride))
        elif kind == "xram":
            regs[idx] = ("xram", (val + delta_words) & 0x00FFFFFF)

    def walk(lo: int, hi: int) -> None:
        nonlocal a_off, x0_off
        pc = lo
        while pc < hi:
            w = pw[pc]
            if 0x0A75D0 <= w <= 0x0A75D4:  # move x:(r5 + imm24), r0..r4
                r_idx = w - 0x0A75D0
                imm = pw[pc + 1] & 0x00FFFFFF
                if imm == in_ptr_off:
                    regs[r_idx] = ("in", 0)
                else:
                    regs[r_idx] = ("wbuf", imm - work_buf_off)
                pc += 2
            elif w == 0x0A75C4:  # move x:(r5 + imm24), x0
                x0_off = pw[pc + 1] & 0x00FFFFFF
                pc += 2
            elif w == 0x22AE00:  # move r5, a
                a_off = 0
                pc += 1
            elif w == 0x0140C0:  # add #imm24, a
                a_off = (a_off + (pw[pc + 1] & 0x00FFFFFF)) & 0x00FFFFFF
                pc += 2
            elif 0x21D000 <= w <= 0x21D300 and (w & 0xFF) == 0:  # move a, r0..r3
                r_idx = (w >> 8) & 0x3
                regs[r_idx] = ("xram", a_off)
                pc += 1
            elif (w & 0xFC00FF) == 0x380000:  # move #imm8, n0..n3
                n_idx = (w >> 16) - 0x38
                nregs[n_idx] = (w >> 8) & 0xFF
                pc += 1
            elif (w & 0xFF00FF) == 0x220000 and ((w >> 8) & 0x18) == 0x10:
                # move rS, rD (e.g. 225100 r2->r1, 227100 r3->r1)
                src_r = (w >> 13) & 0x7
                dst_r = (w >> 8) & 0x7
                if src_r < 5 and dst_r < 5:
                    regs[dst_r] = regs[src_r]
                pc += 1
            elif (w & 0xFFF8FF) == 0x44D800:  # move x:(rK)+, x0
                r_idx = (w >> 8) & 0x7
                x0_off = regs[r_idx][1]
                advance_reg(r_idx, 1)
                pc += 1
            elif (w & 0xFFF8FF) == 0x44C800:  # move x:(rK)+nK, x0
                r_idx = (w >> 8) & 0x7
                advance_reg(r_idx, nregs[r_idx])
                pc += 1
            elif (w & 0xFF00FF) == 0x060090:  # dor #imm8, p:end
                count = (w >> 8) & 0xFF
                rel_end = _dsp56_sext24(pw[pc + 1])
                body_start = pc + 2
                body_end = pc + rel_end + 1
                body_slice = pw[body_start:body_end]
                # Detect nested FDN matrix loop (contains macr +x1,x0,a).
                if 0x2000A3 in body_slice:
                    src_buf = None
                    for i in range(body_start, body_end - 1):
                        if pw[i] == 0x0A75D1:  # move x:(r5 + imm24), r1
                            src_buf = (pw[i + 1] & 0x00FFFFFF) - work_buf_off
                            break
                    if src_buf is None:
                        raise ValueError("FDN matrix input buffer load not found")
                    ops.append((REV_OP_FDN_MAT, src_buf, 0, regs[4][1], regs[3][1]))
                else:
                    for _ in range(count):
                        walk(body_start, body_end)
                pc = body_end
            elif w == 0x0D1080:  # bsr target
                rel = _dsp56_sext24(pw[pc + 1])
                target = pc + rel
                helper = _classify_vec16_helper(pw, target)
                if helper == "add":
                    ops.append((REV_OP_ADD, regs[0][1], 0, regs[1][1], 0))
                    advance_reg(0, work_buf_stride)
                    advance_reg(1, work_buf_stride)
                elif helper == "sum2":
                    ops.append((REV_OP_SUM2, regs[0][1], regs[1][1], regs[2][1], 0))
                    advance_reg(0, work_buf_stride)
                    advance_reg(1, work_buf_stride)
                    advance_reg(2, work_buf_stride)
                elif helper == "scale":
                    ops.append((REV_OP_SCALE, 0, 0, regs[0][1], x0_off))
                    advance_reg(0, work_buf_stride)
                elif helper == "copy":
                    if regs[0][0] == "in":
                        ops.append((REV_OP_COPY_IN, 0, 0, regs[1][1], 0))
                    else:
                        ops.append((REV_OP_COPY, regs[0][1], 0, regs[1][1], 0))
                        advance_reg(0, work_buf_stride)
                    advance_reg(1, work_buf_stride)
                elif helper == "lpf1":
                    ops.append((REV_OP_LPF1, 0, 0, regs[0][1], regs[1][1]))
                    advance_reg(0, work_buf_stride)
                elif helper == "macr_acc":
                    ops.append((REV_OP_MACR_ACC, regs[0][1], 0, regs[1][1], x0_off))
                    advance_reg(0, work_buf_stride)
                    advance_reg(1, work_buf_stride)
                else:
                    raise ValueError(f"Unrecognized reverb helper at +0x{target:03X}")
                pc += 2
            elif w == 0x000000:  # nop
                pc += 1
            else:
                raise ValueError(f"Unexpected reverb mix opcode 0x{w:06X} at +0x{pc:03X}")

    walk(start_pc, end_pc)
    return ops


def _decode_reverb_output(
    pw: tuple[int, ...],
    mix_start: int,
    out_end: int,
    work_buf_off: int,
) -> tuple[list[tuple[int, int, int, int, int, int]], list[tuple[int, int, int]], int]:
    """Decode output mix pairs and ZOH upsample channel routes from PRAM."""
    mix_pairs: list[tuple[int, int, int, int, int, int]] = []
    out_routes: list[tuple[int, int, int]] = []
    skip_2ch_target: int | None = None

    r_vals: dict[int, int] = {}
    a_off = 0
    dst_4ch: int | None = None
    dst_2ch: int | None = None
    pc = mix_start

    # Scan mix-pair section until we reach the first ZOH upsample call (bsr to 067C-style helper).
    while pc < out_end:
        w = pw[pc]
        if 0x0A75D0 <= w <= 0x0A75D4:
            r_vals[w - 0x0A75D0] = pw[pc + 1] & 0x00FFFFFF
            pc += 2
        elif w == 0x22AE00:
            a_off = 0
            pc += 1
        elif w == 0x0140C0:
            a_off = (a_off + (pw[pc + 1] & 0x00FFFFFF)) & 0x00FFFFFF
            pc += 2
        elif w == 0x21D000:
            r_vals[0] = a_off
            pc += 1
        elif w == 0x0D104A:  # beq <4ch_branch> -> ends a mix pair header
            gain_off = r_vals[0]
            er_buf = r_vals[1] - work_buf_off
            fdn_buf = r_vals[2] - work_buf_off
            refl_buf = r_vals[3] - work_buf_off
            if dst_4ch is None:
                # First pair uses r4 loaded before beq for both 2ch and 4ch.
                d_both = r_vals[4] - work_buf_off
                mix_pairs.append((gain_off, er_buf, fdn_buf, refl_buf, d_both, d_both))
            else:
                mix_pairs.append((gain_off, er_buf, fdn_buf, refl_buf, dst_4ch, dst_2ch))
            # Inspect the 2ch/4ch branch tail immediately following beq.
            beq_target = pc + _dsp56_sext24(pw[pc + 1])
            # 2ch path: bsr mix2ch; optional move x:(r5+d2), r4; bra next
            p2 = pc + 2
            if pw[p2] == 0x0D1080:
                p2 += 2
            dst_2ch = None
            if pw[p2] == 0x0A75D4:
                dst_2ch = (pw[p2 + 1] & 0x00FFFFFF) - work_buf_off
                p2 += 2
            if pw[p2] == 0x0D10C0:  # bra
                bra_target = p2 + _dsp56_sext24(pw[p2 + 1])
            else:
                bra_target = beq_target
            # 4ch path at beq_target: bsr mix4ch; optional move x:(r5+d4), r4
            p4 = beq_target
            if pw[p4] == 0x0D1080:
                p4 += 2
            dst_4ch = None
            if pw[p4] == 0x0A75D4:
                dst_4ch = (pw[p4 + 1] & 0x00FFFFFF) - work_buf_off
                p4 += 2
            if bra_target > p4:
                # Final mix pair branches past the 4ch-only output routes.
                skip_2ch_target = bra_target
                pc = p4
                break
            pc = p4
        elif w in (0x0A75C6, 0x0A75C7, 0x0A75CE):  # move x:(r5+imm), y0/y1/a
            pc += 2
        else:
            pc += 1

    # Scan upsample + output mixbin accumulate routes from pc to out_end.
    out_2ch_start = 0
    cur_src: int | None = None
    cur_up: int | None = None
    while pc < out_end:
        if skip_2ch_target is not None and pc == skip_2ch_target:
            out_2ch_start = len(out_routes)
        w = pw[pc]
        if w == 0x0A75D0:  # move x:(r5 + imm), r0
            imm = pw[pc + 1] & 0x00FFFFFF
            if cur_src is None:
                cur_src = imm - work_buf_off
            pc += 2
        elif w == 0x0A75D1:  # move x:(r5 + imm), r1
            imm = pw[pc + 1] & 0x00FFFFFF
            if cur_up is None:
                cur_up = imm - work_buf_off
            else:
                out_routes.append((cur_src, cur_up, imm))
                cur_src = None
                cur_up = None
            pc += 2
        elif w in (0x0140C0, 0x0D1080, 0x0D10C0):
            pc += 2
        else:
            pc += 1

    if not mix_pairs or not out_routes:
        raise ValueError("Failed to decode reverb output mix/route tables")
    return mix_pairs, out_routes, out_2ch_start


def _extract_reverb_layout(pw: tuple[int, ...]) -> list[int]:
    """Read all reverb XRAM offsets, counts, strides, and routing ops from PRAM.

    Every value is decoded from the decrypted FX PRAM instruction stream by
    instruction word offset/pattern; no layout values or buffer indices are
    stored as literals here.
    """
    if len(pw) <= 0x463:
        raise ValueError("Reverb PRAM image shorter than expected")

    flags_xram_off = _dsp56_short_off(pw[0x002])
    ramp_trigger_bit = _dsp56_bit5(pw[0x044])
    input_lpf_off = pw[0x1B4] & 0x00FFFFFF
    fdn_count = _dsp56_imm8(pw[0x25E])

    scratch_base_off = _dsp56_short_off(pw[0x010])
    in_ptr_off = pw[0x1AB] & 0x00FFFFFF
    out_ptr_off = pw[0x2F3] & 0x00FFFFFF
    out_ch_off = pw[0x29B] & 0x00FFFFFF
    work_buf_off = _dsp56_imm6(pw[0x198])
    work_buf_count = _dsp56_imm8(pw[0x19B])
    work_buf_stride = _dsp56_imm6(pw[0x19E])
    line_tbl_off = pw[0x008] & 0x00FFFFFF
    line_tbl_count = _dsp56_imm8(pw[0x3E1])
    elliptic_xram_off = pw[0x01A] & 0x00FFFFFF

    desc_stride = _dsp56_imm8(pw[0x38A])
    desc_words = _dsp56_imm8(pw[0x38C])
    wr_desc_off = pw[0x388] & 0x00FFFFFF
    wr_desc_ctrl = pw[0x38E] & 0x00FFFFFF
    wr_desc_count = pw[0x390] & 0x00FFFFFF
    rd_desc_off = pw[0x33E] & 0x00FFFFFF
    rd_desc_ctrl = pw[0x394] & 0x00FFFFFF
    rd_desc_count = pw[0x396] & 0x00FFFFFF
    wr_dsp_ptr_off = pw[0x39E] & 0x00FFFFFF
    rd_dsp_ptr_off = pw[0x3B3] & 0x00FFFFFF

    wr_buf_runs = [
        (_dsp56_short_off(pw[0x3A0]), 1, 0),
        (_dsp56_short_off(pw[0x3A2]), _dsp56_imm8(pw[0x3A3]), _dsp56_imm6(pw[0x3A6])),
        (_dsp56_short_off(pw[0x3A7]), _dsp56_imm8(pw[0x3A8]), _dsp56_imm6(pw[0x3AB])),
        (_dsp56_short_off(pw[0x3AC]), _dsp56_imm8(pw[0x3AD]), _dsp56_imm6(pw[0x3B0])),
    ]
    rd_bind_shared_count = _dsp56_imm8(pw[0x3C4])
    rd_bind_pair_lines = _dsp56_imm8(pw[0x3C9])
    rd_bind_pair_taps = _dsp56_imm8(pw[0x3CD])
    rd_bind_tail_count = _dsp56_imm8(pw[0x3D3])

    st_er0_tbl_off = pw[0x400] & 0x00FFFFFF
    st_er0_wr_off = (st_er0_tbl_off + pw[0x403]) & 0x00FFFFFF
    st_er0_rd_off = (st_er0_wr_off + pw[0x406]) & 0x00FFFFFF
    st_er0_count = pw[0x40A] & 0x00FFFFFF

    st_er1_tbl_off = pw[0x40F] & 0x00FFFFFF
    st_er1_wr_off = pw[0x413] & 0x00FFFFFF
    st_er1_rd_off = (st_er1_wr_off + pw[0x416]) & 0x00FFFFFF
    st_er1_base_off = pw[0x419] & 0x00FFFFFF
    st_er1_count = pw[0x41B] & 0x00FFFFFF

    st_diff_tbl_off = pw[0x420] & 0x00FFFFFF
    st_diff_wr_off = (st_diff_tbl_off + pw[0x423]) & 0x00FFFFFF
    st_diff_rd_off = (st_diff_wr_off + pw[0x426]) & 0x00FFFFFF
    st_diff_count = _dsp56_imm8(pw[0x42A])

    st_stereo_wr_off = pw[0x433] & 0x00FFFFFF
    st_stereo_rd_off = (st_stereo_wr_off + pw[0x436]) & 0x00FFFFFF
    st_stereo_delay_off = pw[0x43D] & 0x00FFFFFF
    st_stereo_count = _dsp56_imm8(pw[0x43A])

    dyn0_tbl_off = pw[0x445] & 0x00FFFFFF
    dyn0_wr_off = (dyn0_tbl_off + pw[0x448]) & 0x00FFFFFF
    dyn0_rd_off = (dyn0_wr_off + pw[0x44B]) & 0x00FFFFFF
    dyn0_lines = _dsp56_imm8(pw[0x44E])
    dyn0_taps_per_line = pw[0x452] & 0x00FFFFFF

    dyn1_wr_off = pw[0x458] & 0x00FFFFFF
    dyn1_rd_off = (dyn1_wr_off + pw[0x45B]) & 0x00FFFFFF
    dyn1_tbl_off = pw[0x45F] & 0x00FFFFFF
    dyn1_count = _dsp56_imm8(pw[0x463])

    ramp_tgt_off = pw[0x15B] & 0x00FFFFFF
    ramp_cur_off = (ramp_tgt_off + pw[0x15E]) & 0x00FFFFFF
    ramp_count = _dsp56_imm8(pw[0x167])
    ramp_step_off = pw[0x081] & 0x00FFFFFF

    xfade_mask_off = pw[0x087] & 0x00FFFFFF
    xfade_phase_off = pw[0x083] & 0x00FFFFFF
    xfade_step_off = pw[0x130] & 0x00FFFFFF
    xfade_gain_off = pw[0x133] & 0x00FFFFFF
    xfade_rd_off = pw[0x0AB] & 0x00FFFFFF
    xfade_wr_off = pw[0x0D3] & 0x00FFFFFF
    xfade_wr_inc_off = pw[0x0D5] & 0x00FFFFFF
    xfade_tbl_off = pw[0x0DF] & 0x00FFFFFF
    xfade_phase_mid = pw[0x0A3] & 0x00FFFFFF
    xfade_phase_end = pw[0x0A7] & 0x00FFFFFF
    xfade_fade_out_step = pw[0x12E] & 0x00FFFFFF
    xfade_fade_in_step = pw[0x146] & 0x00FFFFFF
    xfade_init_gain = _dsp56_imm8(pw[0x131]) << 16
    xfade_bits = [_dsp56_bit5(pw[i]) for i in (0x0C3, 0x0C5, 0x0C7, 0x0C9, 0x0CB)]
    xfade_er1_tmp_off = (st_er1_rd_off + pw[0x0F4] + pw[0x0F9]) & 0x00FFFFFF
    xfade_stereo_tmp_off = (st_stereo_rd_off + _dsp56_imm6(pw[0x10D])) & 0x00FFFFFF

    mix_gain_y0_off = pw[0x297] & 0x00FFFFFF
    mix_gain_y1_off = pw[0x299] & 0x00FFFFFF

    ops = _decode_reverb_ops(pw, 0x1CE, 0x28A, work_buf_off, work_buf_stride, in_ptr_off)
    mix_pairs, out_routes, out_2ch_start = _decode_reverb_output(pw, 0x28A, 0x30A, work_buf_off)

    words = [
        flags_xram_off,
        ramp_trigger_bit,
        input_lpf_off,
        fdn_count,
        scratch_base_off,
        in_ptr_off,
        out_ptr_off,
        out_ch_off,
        work_buf_off,
        work_buf_count,
        work_buf_stride,
        line_tbl_off,
        line_tbl_count,
        elliptic_xram_off,
        desc_stride,
        desc_words,
        wr_desc_off,
        wr_desc_ctrl,
        wr_desc_count,
        rd_desc_off,
        rd_desc_ctrl,
        rd_desc_count,
        wr_dsp_ptr_off,
        rd_dsp_ptr_off,
        len(wr_buf_runs),
    ]
    for off, cnt, step in wr_buf_runs:
        words.extend((off, cnt, step))
    words.extend(
        (
            rd_bind_shared_count,
            rd_bind_pair_lines,
            rd_bind_pair_taps,
            rd_bind_tail_count,
            st_er0_tbl_off,
            st_er0_wr_off,
            st_er0_rd_off,
            st_er0_count,
            st_er1_tbl_off,
            st_er1_wr_off,
            st_er1_rd_off,
            st_er1_base_off,
            st_er1_count,
            st_diff_tbl_off,
            st_diff_wr_off,
            st_diff_rd_off,
            st_diff_count,
            st_stereo_wr_off,
            st_stereo_rd_off,
            st_stereo_delay_off,
            st_stereo_count,
            dyn0_tbl_off,
            dyn0_wr_off,
            dyn0_rd_off,
            dyn0_lines,
            dyn0_taps_per_line,
            dyn1_tbl_off,
            dyn1_wr_off,
            dyn1_rd_off,
            dyn1_count,
            ramp_tgt_off,
            ramp_cur_off,
            ramp_count,
            ramp_step_off,
            xfade_mask_off,
            xfade_phase_off,
            xfade_step_off,
            xfade_gain_off,
            xfade_rd_off,
            xfade_wr_off,
            xfade_wr_inc_off,
            xfade_tbl_off,
            xfade_phase_mid,
            xfade_phase_end,
            xfade_fade_out_step,
            xfade_fade_in_step,
            xfade_init_gain,
            *xfade_bits,
            xfade_er1_tmp_off,
            xfade_stereo_tmp_off,
            mix_gain_y0_off,
            mix_gain_y1_off,
            len(ops),
        )
    )
    for op in ops:
        words.extend(op)
    words.append(len(mix_pairs))
    for mp in mix_pairs:
        words.extend(mp)
    words.extend((len(out_routes), out_2ch_start))
    for rt in out_routes:
        words.extend(rt)
    return words


def pack_stage(kind: int, fx: dict) -> bytes:
    """Serialize one DspGpStage matching dsp_params.c (structure + locations only)."""
    xw = fx["xram_words"]
    pw = fx["pram_words"]
    yram_base = xw[2] if len(xw) > 2 else 0
    out = bytearray()
    out += struct.pack(
        "<5I",
        kind,
        fx["xram_addr"],
        yram_base,
        fx["scratch_off"],
        fx["scratch_bytes"],
    )

    if kind == STAGE_SPLITTER:
        flags_off = _dsp56_short_off(pw[0x02])
        out_addrs_off = _dsp56_lea_off(pw[0x0B])
        gains_off = _dsp56_lea_off(pw[0x0C])
        num_outs_off = _dsp56_short_off(pw[0x0F])
        in_addr_off = pw[0x13] & 0x00FFFFFF
        mix_bit = _dsp56_bit5(pw[0x1B])
        out += struct.pack(
            "<6I",
            flags_off,
            in_addr_off,
            out_addrs_off,
            num_outs_off,
            gains_off,
            mix_bit,
        )

    elif kind == STAGE_DUAL_BIQUAD:
        flags_off = _dsp56_short_off(pw[0x02])
        mid_gain_init = pw[PRAM_IDX_BIQUAD_MID_GAIN] & 0x00FFFFFF
        mid_gain_off = _dsp56_short_off(pw[0x09])
        in_addr_off = pw[0x0F] & 0x00FFFFFF
        out_addr_off = pw[0x11] & 0x00FFFFFF
        bq1_off = _dsp56_lea_off(pw[0x15])
        bq2_off = _dsp56_lea_off(pw[0x32])
        pre_shift = (pw[0x2D] >> 1) & 0x3F
        mix_bit = _dsp56_bit5(pw[0x4B])
        # The program keeps both stages' DF1 history in Y memory at the address held
        # in X:(base+hist_ptr_off) ("move x:(r5+n),r4"), and the output buffer's
        # previous sample (for accumulate) in X:(base+save_off).
        hist_ptr_off = pw[0x17] & 0x00FFFFFF
        save_off = _dsp56_short_off(pw[0x1F])
        out += struct.pack(
            "<14I",
            flags_off,
            in_addr_off,
            out_addr_off,
            mid_gain_off,
            bq1_off,
            bq2_off,
            mid_gain_init,
            pre_shift,
            2,
            2,
            0,
            mix_bit,
            hist_ptr_off,
            save_off,
        )

    elif kind == STAGE_COMB_DELAY:
        flags_off = _dsp56_short_off(pw[0x02])
        y_base_off = _dsp56_short_off(pw[0x07])
        wr_off = _dsp56_short_off(pw[0x08])
        y_size_off = _dsp56_short_off(pw[0x0A])
        y_end_off = _dsp56_short_off(pw[0x0C])
        in_src_off = _dsp56_short_off(pw[0x0D])
        in_ptr_off = _dsp56_short_off(pw[0x0E])
        mod_src_off = _dsp56_short_off(pw[0x0F])
        mod_ptr_off = _dsp56_short_off(pw[0x10])
        out_src_off = _dsp56_short_off(pw[0x11])
        out_ptr_off = _dsp56_short_off(pw[0x12])
        depth_off = _dsp56_short_off(pw[0x21])
        wet_gain_off = _dsp56_short_off(pw[0x35])
        mix_bit = _dsp56_bit5(pw[0x40])
        out += struct.pack(
            "<14I",
            y_base_off,
            y_size_off,
            flags_off,
            in_src_off,
            mod_src_off,
            out_src_off,
            wet_gain_off,
            depth_off,
            wr_off,
            y_end_off,
            in_ptr_off,
            mod_ptr_off,
            out_ptr_off,
            mix_bit,
        )

    elif kind == STAGE_MIX2TO1:
        flags_off = _dsp56_short_off(pw[0x02])
        in_a_off = pw[0x0F] & 0x00FFFFFF
        in_b_off = pw[0x11] & 0x00FFFFFF
        out_off = pw[0x13] & 0x00FFFFFF
        gain_a_off = _dsp56_short_off(pw[0x15])
        gain_b_off = _dsp56_short_off(pw[0x16])
        mix_bit = _dsp56_bit5(pw[0x1B])
        out += struct.pack(
            "<7I",
            flags_off,
            in_a_off,
            in_b_off,
            out_off,
            gain_a_off,
            gain_b_off,
            mix_bit,
        )

    elif kind == STAGE_FDN_REVERB:
        ramp_frames = pw[PRAM_IDX_REVERB_RAMP_FRAMES] & 0x00FFFFFF
        ramp_factor = pw[PRAM_IDX_REVERB_RAMP_FACTOR] & 0x00FFFFFF
        out_shift = (pw[0x31E] >> 1) & 0x3F
        input_scale = _dsp56_imm8(pw[0x1A9]) << 16
        elliptic_bypass = 1 if pw[0x35E] == 0x00000C else 0
        ellip_idxs = (0x1F, 0x22, 0x25, 0x28, 0x2B, 0x33, 0x36, 0x39, 0x3C, 0x3F)
        ellip_coeffs = [pw[idx] & 0x00FFFFFF for idx in ellip_idxs]
        layout_words = _extract_reverb_layout(pw)
        out += struct.pack(
            f"<5I10I{len(layout_words)}I",
            ramp_frames,
            ramp_factor,
            out_shift,
            input_scale,
            elliptic_bypass,
            *ellip_coeffs,
            *layout_words,
        )

    elif kind == STAGE_XTALK:
        flags_off = _dsp56_short_off(pw[0x02])
        iir_a1_init = pw[PRAM_IDX_XTALK_A1] & 0x00FFFFFF
        iir_a1_off = _dsp56_short_off(pw[0x09])
        iir_b0_init = pw[PRAM_IDX_XTALK_B0] & 0x00FFFFFF
        iir_b0_off = pw[0x0D] & 0x00FFFFFF
        in_addrs_off = pw[0x22] & 0x00FFFFFF
        out_addrs_off = pw[0x26] & 0x00FFFFFF
        enable_bit = _dsp56_bit5(pw[0x5D])
        delay_len = _dsp56_imm6(pw[0x6B]) if len(pw) > 0x6B else 11
        # Per pair the program keeps everything in X memory (r5 = base): the two
        # delay lines ("add #d,a" -> r3/r4), the two 1-pole filter states
        # ("lua (r5+z),r0", second state at r0+z_r_rel) and the line position (n3,
        # "move x:(r5+pos),n3"). Pair 0 is the subroutine at p:0x21, pair 1 at p:0x35.
        z_r_rel = _dsp56_short_off(pw[0x51])
        pair_dl = [_dsp56_imm6(pw[0x2A]), _dsp56_imm6(pw[0x3E])]
        pair_dr = [_dsp56_imm6(pw[0x2D]), _dsp56_imm6(pw[0x41])]
        pair_z = [_dsp56_lua_off(pw[0x32]), _dsp56_lua_off(pw[0x46])]
        pair_pos = [pw[0x30] & 0x00FFFFFF, pw[0x44] & 0x00FFFFFF]
        out += struct.pack(
            "<19I",
            2,
            delay_len,
            iir_a1_init,
            iir_b0_init,
            iir_a1_off,
            iir_b0_off,
            in_addrs_off,
            out_addrs_off,
            flags_off,
            enable_bit,
            z_r_rel,
            *pair_dl,
            *pair_dr,
            *pair_z,
            *pair_pos,
        )

    elif kind == STAGE_DECIMATOR:
        flags_off = _dsp56_short_off(pw[0x02])
        in_addr_off = pw[0x10] & 0x00FFFFFF
        out_addr_off = pw[0x12] & 0x00FFFFFF
        phase_off = _dsp56_short_off(pw[0x13])
        ratio_off = _dsp56_short_off(pw[0x14])
        gain_off = _dsp56_short_off(pw[0x15])
        post_mul_count = _dsp56_imm8(pw[0x20])
        # Output DMA descriptor at X:(base+desc_off) ("lua (r5+n),r0"); each frame
        # the program writes the sample count to desc+count_slot and runs it (a
        # circular scratch chain, offset written back by the DMA engine).
        desc_off = _dsp56_lua_off(pw[0x28])
        count_slot = _dsp56_short_off(pw[0x29])
        out += struct.pack(
            "<10I",
            flags_off,
            in_addr_off,
            out_addr_off,
            ratio_off,
            gain_off,
            phase_off,
            post_mul_count,
            fx["scratch_bytes"],
            desc_off,
            count_slot,
        )

    else:
        raise ValueError(f"Unsupported stage kind {kind}")

    return bytes(out)


def build_ndsp_blob(
    superexec: bytes,
    fx_raw: bytes,
    dolby_raw: bytes,
    cipher_seed: int,
) -> bytes | None:
    """Verify hashes, extract all parameters, and serialize an NDSP v4 blob.

    Returns None when any image hash is unrecognized (clean interpreter fallback).
    """
    se_hash = hashlib.sha256(superexec).hexdigest()
    fx_hash = hashlib.sha256(fx_raw).hexdigest()
    ep_hash = hashlib.sha256(dolby_raw).hexdigest()
    if (
        se_hash != KNOWN_GP_SUPEREXEC_SHA256
        or fx_hash != KNOWN_GP_FX_SHA256
        or ep_hash != KNOWN_EP_DOLBY_SHA256
    ):
        return None

    dec_fx, effects = decrypt_fx_image(fx_raw, cipher_seed)
    if len(effects) != len(GP_STAGE_KINDS):
        return None

    # Reconstruct GP PRAM layout (SuperExec + downloaded effects at P:$0171) for FNV-1a.
    se_words = list(struct.unpack_from(f"<{len(superexec) // 4}I", superexec, 0))
    commit_params = _decode_superexec_commit(se_words)
    ring_base, ring_stride, ring_mixbins = _decode_superexec_ring(se_words)

    code_words = struct.unpack_from("<I", dec_fx, 0x804)[0]
    fx_pram = list(struct.unpack_from(f"<{code_words}I", dec_fx, 0x818))
    gp_pram = [0] * DSP_PRAM_SIZE
    for i, w in enumerate(se_words):
        gp_pram[i] = w & 0x00FFFFFF
    for i, w in enumerate(fx_pram):
        if 0x0171 + i < DSP_PRAM_SIZE:
            gp_pram[0x0171 + i] = w & 0x00FFFFFF
    gp_fnv1a = fnv1a_pram(gp_pram)

    # Reconstruct live EP PRAM boot (P:$0000..$00C7) and loader (P:$0180..$02FE)
    # regions and hash only the immutable code ranges (skipping frame counter at
    # P:$0007, TOC/pingpong at P:$0100..$0123, DMA/meters at P:$019E..$01BA, and
    # dynamic overlays at P:$0300+).
    dolby_virt = dolby_raw.ljust(DOLBY_VIRT_LEN, b"\x00")
    ep_pram = [0] * DSP_PRAM_SIZE
    boot_words = struct.unpack_from("<200I", dolby_virt, 0x0000)
    loader_words = struct.unpack_from("<383I", dolby_virt, 0x0320)
    for i, w in enumerate(boot_words):
        ep_pram[i] = w & 0x00FFFFFF
    for i, w in enumerate(loader_words):
        ep_pram[0x0180 + i] = w & 0x00FFFFFF
    ep_hash_ranges = [
        (0x0000, 7),
        (0x0008, 192),
        (0x0180, 30),
        (0x01BB, 324),
    ]
    ep_fnv1a = fnv1a_pram_ranges(ep_pram, ep_hash_ranges)

    ov5 = struct.unpack_from(f"<{DOLBY_OV5_WORDS}I", dolby_virt, DOLBY_OV5_REL_OFF)
    ov4 = struct.unpack_from(f"<{DOLBY_OV4_WORDS}I", dolby_virt, DOLBY_OV4_REL_OFF)

    stereo_l = [ov5[OV5_W_LR], ov5[OV5_W_C], 0, ov5[OV5_W_SUR], 0]
    stereo_r = [0, ov5[OV5_W_C], ov5[OV5_W_LR], 0, ov5[OV5_W_SUR]]
    mono_c = [ov4[OV4_W_L], ov4[OV4_W_C], ov4[OV4_W_R], ov4[OV4_W_LS], ov4[OV4_W_RS]]

    stage_blobs = [
        pack_stage(kind, fx)
        for kind, fx in zip(GP_STAGE_KINDS, effects)
    ]

    out = bytearray()
    out += struct.pack("<IIQQ", NDSP_MAGIC, NDSP_VERSION, gp_fnv1a, ep_fnv1a)
    out += bytes.fromhex(fx_hash)
    out += bytes.fromhex(ep_hash)
    out += struct.pack(
        "<3I6I14I",
        len(stage_blobs),
        ring_base,
        ring_stride,
        *ring_mixbins,
        *commit_params,
    )
    for sb in stage_blobs:
        out += sb

    # EP block (structure + locations only).
    out += struct.pack("<I", 1)
    out += struct.pack("<5I", *(w & 0x00FFFFFF for w in stereo_l))
    out += struct.pack("<5I", *(w & 0x00FFFFFF for w in stereo_r))
    out += struct.pack("<5I", *(w & 0x00FFFFFF for w in mono_c))
    out += struct.pack(
        "<12I",
        0x0BC0, 1, 2, 3, 16, 17,
        0x01AB, 0x0116, 0x010E,
        0x0500, 0x0600,
        0x0007,
    )
    out += struct.pack("<I", len(ep_hash_ranges))
    for start, count in ep_hash_ranges:
        out += struct.pack("<2I", start, count)

    return bytes(out)


def extract_dsp_params(xbe_path: Path, mgf_path: Path, out_path: Path) -> bool:
    """Extract parameters from disc images into out_path.

    Returns True if parameters were extracted, False if skipped (unknown hash).
    """
    xbe = xbe_path.read_bytes()
    sections = parse_xbe_sections(xbe)
    if "DSOUND" not in sections or "DOLBY" not in sections:
        return False

    _, _, ds_ra, ds_rsz = sections["DSOUND"]
    _, _, db_ra, db_rsz = sections["DOLBY"]
    dsound = xbe[ds_ra : ds_ra + ds_rsz]
    dolby_raw = xbe[db_ra : db_ra + db_rsz]

    superexec = dsound[DSOUND_SUPEREXEC_REL_OFF : DSOUND_SUPEREXEC_REL_OFF + DSOUND_SUPEREXEC_LEN]
    hi = struct.unpack_from("<I", dsound, DSOUND_CIPHER_HI_REL_OFF)[0]
    lo = struct.unpack_from("<I", dsound, DSOUND_CIPHER_LO_REL_OFF)[0]
    cipher_seed = (hi << 32) | lo

    mgf = Mgf(mgf_path)
    fx_raw = mgf.file("Sound/Images/ma2dspfx.bin")

    blob = build_ndsp_blob(superexec, fx_raw, dolby_raw, cipher_seed)
    if blob is None:
        return False

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    return True


def installer_step_stub(game_files_dir: Path, output_dir: Path) -> Path | None:
    """Stub for the installer pipeline (to be wired into install.py on 1.x).

    Integration notes for the 1.x release lead:
      1. After copying/extracting game_files/{ma2.xbe, movies.mgf}, call:
             installer_step_stub(game_files_dir, install_dir)
      2. This writes <install_dir>/dsp_params.ndsp when the disc images match
         the verified SHA-256 digests, or returns None on an unknown disc so
         the runtime stays on the DSP56300 interpreter.
      3. At runtime native runs by default (RECOMP_APU_NATIVE_DSP=0 turns it off); optionally
         RECOMP_APU_DSP_PARAMS=<path> (defaults to dsp_params.ndsp beside the
         executable).
    """
    xbe_path = game_files_dir / "ma2.xbe"
    mgf_path = game_files_dir / "movies.mgf"
    if not xbe_path.is_file() or not mgf_path.is_file():
        return None
    out_path = output_dir / "dsp_params.ndsp"
    if extract_dsp_params(xbe_path, mgf_path, out_path):
        return out_path
    return None


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Extract native DSP parameters from owned disc images.")
    ap.add_argument("--game-dir", type=Path, help="Directory containing ma2.xbe and movies.mgf")
    ap.add_argument("--xbe", type=Path, help="Path to ma2.xbe")
    ap.add_argument("--mgf", type=Path, help="Path to movies.mgf")
    ap.add_argument("--out", type=Path, required=True, help="Output .ndsp parameter file path")
    args = ap.parse_args(argv)

    xbe_path = args.xbe or (args.game_dir / "ma2.xbe" if args.game_dir else None)
    mgf_path = args.mgf or (args.game_dir / "movies.mgf" if args.game_dir else None)
    if not xbe_path or not mgf_path:
        ap.error("Provide --game-dir or both --xbe and --mgf")

    if not xbe_path.is_file() or not mgf_path.is_file():
        print("dsp_extract: source image missing; skipping (interpreter fallback)")
        return 0

    ok = extract_dsp_params(xbe_path, mgf_path, args.out)
    if ok:
        print(f"dsp_extract: wrote {args.out} ({args.out.stat().st_size} bytes)")
    else:
        print("dsp_extract: unknown image hash; skipping (interpreter fallback)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
