"""A small BC7 (BPTC) block decoder, used to read the enhanced texture pack's own upscaled button sprites.

Tables: the standard BC7 partition masks (2 subsets: 1 bit per texel; 3 subsets: 2 bits per texel)
and anchor texel positions. Pure Python, deterministic integer arithmetic.

  decode_bc7(data, width, height) -> RGBA bytes (row-major)
"""

P2 = (
    52428, 34952, 61166, 60616, 51328, 65260, 65224, 60544, 51200, 65516, 65152, 59392,
    65512, 65280, 65520, 61440, 63248, 142, 28928, 2254, 140, 29456, 12544, 36046,
    2188, 12560, 26214, 13932, 6120, 4080, 29070, 14748, 43690, 61680, 23130, 13260,
    15420, 21930, 38550, 42330, 29646, 5064, 12876, 15324, 27030, 49980, 39270, 1632,
    626, 1252, 20032, 10016, 51510, 37740, 14790, 25500, 37686, 40134, 33150, 59160,
    52464, 4044, 30532, 60962,
)
P3 = (
    2858963024, 1784303680, 1515864576, 1414570152, 2779054080, 2694860880, 1431675040, 1515868240,
    2857697280, 2857719040, 2863289600, 2425393296, 2492765332, 2762253476, 2846200912, 705315408,
    2777960512, 172118100, 2779096320, 1436590240, 2829603924, 1785348160, 2762231808, 437912832,
    5285028, 2862977168, 342452500, 1768494080, 2693105056, 2860651540, 1352967248, 1784283648,
    2846195712, 1351655592, 2829094992, 606348324, 11162880, 613566756, 608801316, 1352993360,
    1342874960, 2863285316, 1717960704, 2778768800, 1352683680, 1764256040, 1152035396, 1717986816,
    2856600644, 1420317864, 2508232064, 2526451200, 2824098984, 2157286784, 2853442580, 2526412800,
    2863272980, 2689618080, 2695210400, 2516582400, 1082146944, 2846402984, 2863311428, 709513812,
)
A2 = (
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
    15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15,
)
A3A = (
    3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5, 15, 15,
    8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5, 10, 8, 13, 15, 12, 3, 3,
)
A3B = (
    15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6, 10, 15, 15, 10, 8,
    15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8,
)

W2 = (0, 21, 43, 64)
W3 = (0, 9, 18, 27, 37, 46, 55, 64)
W4 = (0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64)
# mode: subsets, partition bits, rotation bits, index-selection bits, colour bits, alpha bits, endpoint P-bits, shared P-bits, index bits, second index bits
MODES = ((3, 4, 0, 0, 4, 0, 1, 0, 3, 0), (2, 6, 0, 0, 6, 0, 0, 1, 3, 0), (3, 6, 0, 0, 5, 0, 0, 0, 2, 0), (2, 6, 0, 0, 7, 0, 1, 0, 2, 0),
         (1, 0, 2, 1, 5, 6, 0, 0, 2, 3), (1, 0, 2, 0, 7, 8, 0, 0, 2, 2), (1, 0, 0, 0, 7, 7, 1, 0, 4, 0), (2, 6, 0, 0, 5, 5, 1, 0, 2, 0))


def _expand(v, bits):
    v <<= 8 - bits
    return v | (v >> bits)


def _interp(a, b, w):
    return ((64 - w) * a + w * b + 32) >> 6


def block(blk):
    """16 RGBA tuples from one 16-byte block."""
    v = int.from_bytes(blk, 'little')
    if not v & 0xFF:
        return [(0, 0, 0, 0)] * 16
    mode = (v & -v).bit_length() - 1
    if mode > 7:
        return [(0, 0, 0, 0)] * 16
    pos = mode + 1
    ns, pb, rb, isb, cb, ab, epb, spb, ib, ib2 = MODES[mode]

    def take(n):
        nonlocal pos
        r = (v >> pos) & ((1 << n) - 1); pos += n
        return r
    part = take(pb); rot = take(rb); sel = take(isb)
    ne = ns * 2
    ends = [[0, 0, 0, 255] for _ in range(ne)]
    for ch in range(3):
        for e in range(ne):
            ends[e][ch] = take(cb)
    if ab:
        for e in range(ne):
            ends[e][3] = take(ab)
    cbits, abits = cb, ab
    if epb:
        for e in range(ne):
            p = take(1)
            for ch in range(4 if ab else 3):
                ends[e][ch] = (ends[e][ch] << 1) | p
        cbits += 1; abits += 1 if ab else 0
    if spb:
        for s in range(ns):
            p = take(1)
            for e in (2 * s, 2 * s + 1):
                for ch in range(3):
                    ends[e][ch] = (ends[e][ch] << 1) | p
        cbits += 1
    for e in ends:
        for ch in range(3):
            e[ch] = _expand(e[ch], cbits)
        if ab:
            e[3] = _expand(e[3], abits)
    if ns == 1:
        subset = [0] * 16; anchors = (0,)
    elif ns == 2:
        m = P2[part]; subset = [(m >> i) & 1 for i in range(16)]; anchors = (0, A2[part])
    else:
        m = P3[part]; subset = [(m >> (2 * i)) & 3 for i in range(16)]; anchors = (0, A3A[part], A3B[part])

    def indices(bits):
        out = []
        for i in range(16):
            n = bits - 1 if (i in anchors if ns > 1 else i == 0) else bits
            out.append(take(n))
        return out
    idx = indices(ib)
    idx2 = indices(ib2) if ib2 else None
    weights = {2: W2, 3: W3, 4: W4}
    out = []
    for i in range(16):
        s = subset[i]; e0, e1 = ends[2 * s], ends[2 * s + 1]
        if idx2 is None:
            w = weights[ib][idx[i]]
            px = [_interp(e0[ch], e1[ch], w) for ch in range(4)]
        else:
            ci, ai, cbw, abw = (idx[i], idx2[i], ib, ib2) if not sel else (idx2[i], idx[i], ib2, ib)
            wc, wa = weights[cbw][ci], weights[abw][ai]
            px = [_interp(e0[ch], e1[ch], wc) for ch in range(3)] + [_interp(e0[3], e1[3], wa)]
        if rot:
            px[3], px[rot - 1] = px[rot - 1], px[3]
        out.append(tuple(px))
    return out


def decode_bc7(data, width, height):
    out = bytearray(width * height * 4)
    bx = (width + 3) // 4
    for by in range((height + 3) // 4):
        for x in range(bx):
            o = (by * bx + x) * 16
            px = block(data[o:o + 16])
            for i, p in enumerate(px):
                yy, xx = by * 4 + i // 4, x * 4 + i % 4
                if yy < height and xx < width:
                    q = (yy * width + xx) * 4
                    out[q:q + 4] = bytes(p)
    return bytes(out)


def read_dds_rgba(blob):
    """(width, height, RGBA bytes of the top mip) from a BC7 or uncompressed 32-bit DDS file."""
    import struct
    if blob[:4] != b'DDS ':
        raise ValueError('not a DDS file')
    h, w = struct.unpack_from('<II', blob, 12)
    fourcc = blob[84:88]
    if fourcc == b'DX10':
        fmt = struct.unpack_from('<I', blob, 128)[0]; data = blob[148:]
        if fmt in (98, 99):
            return w, h, decode_bc7(data, w, h)
        if fmt in (28, 29, 87, 91):
            px = data[:w * h * 4]
            if fmt in (87, 91):
                px = bytes(px[i ^ 2 if i % 2 == 0 else i] for i in range(len(px)))     # BGRA -> RGBA
            return w, h, bytes(px)
        raise ValueError('unsupported DDS format %d' % fmt)
    flags, bits, rmask = struct.unpack_from('<III', blob, 80)[0], struct.unpack_from('<I', blob, 88)[0], struct.unpack_from('<I', blob, 92)[0]
    if bits == 32:
        px = blob[128:128 + w * h * 4]
        if rmask == 0x00FF0000:
            px = bytes(px[i ^ 2 if i % 2 == 0 else i] for i in range(len(px)))
        return w, h, bytes(px)
    raise ValueError('unsupported DDS file')
