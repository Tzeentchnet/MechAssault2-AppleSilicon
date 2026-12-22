"""Small fuzz seeds made from real files (never committed): libFuzzer explores a 4 KB scenario far better than a
4 MB one, so each real .ma2map is cut down to its scenario.ini, the first objects of world.wdf and a few short files,
then packed again as a plain and as a block-compressed MGF archive.

    py -3.13 tests/fuzz/seedgen.py ma2map OUT_DIR SOURCE_DIR [SOURCE_DIR ...]
"""
import struct
import sys
import zlib
from pathlib import Path


def path_key(path):
    c = 0xFFFFFFFF
    for ch in path.replace('/', '\\').lower().encode('latin-1', 'replace'):
        c ^= ch
        for _ in range(8):
            c = (c >> 1) ^ 0xEDB88320 if c & 1 else c >> 1
    return c


def mgf_read(data):
    """{path: bytes} of a plain or block-compressed MGF v4 archive."""
    if data[4:8] == struct.pack('<I', 0xC5735A0F):
        count, total, block = struct.unpack_from('<I', data, 8)[0], struct.unpack_from('<I', data, 12)[0], struct.unpack_from('<I', data, 20)[0]
        out = bytearray()
        for i in range(count):
            start, length, _ = struct.unpack_from('<III', data, 32 + i * 12)
            out += zlib.decompress(data[start:start + length])
        data = bytes(out[:total])
    h = struct.unpack_from('<16I', data, 0)
    fc, fo, dc, do, sl, so = h[3], h[5], h[6], h[8], h[9], h[10]
    rows = [struct.unpack_from('<6i', data, do + i * 24) for i in range(dc)]

    def name(off):
        e = data.index(b'\0', so + off)
        return data[so + off:e].decode('latin-1')
    files = {}
    for f in range(fc):
        r = struct.unpack_from('<8I', data, fo + f * 32)
        parts, i = [], r[0]
        while i > 0 and len(parts) < 32:
            parts.append(name(rows[i][4])); i = rows[i][1]
        files['/'.join(reversed(parts))] = data[r[6]:r[6] + r[3]]
    return files


def mgf_write(files, compressed=False, block=4096):
    """The layout of ma2_scenario.c w_write (dirs in DFS order, 16-byte aligned data)."""
    nodes = [{'name': '\\', 'parent': -1, 'kids': [], 'dir': True, 'file': None}]

    def child(parent, nm, is_dir):
        for k in nodes[parent]['kids']:
            if nodes[k]['dir'] == is_dir and nodes[k]['name'].lower() == nm.lower():
                return k
        nodes.append({'name': nm, 'parent': parent, 'kids': [], 'dir': is_dir, 'file': None})
        nodes[parent]['kids'].append(len(nodes) - 1)
        return len(nodes) - 1
    paths = list(files)
    for fi, p in enumerate(paths):
        segs = [s for s in p.split('/') if s]
        par = 0
        for j, s in enumerate(segs):
            par = child(par, s, j < len(segs) - 1)
        nodes[par]['file'] = fi
    order, stack = [], [0]
    while stack:
        i = stack.pop(); order.append(i); stack.extend(reversed(nodes[i]['kids']))
    row_of = {n: r for r, n in enumerate(order)}
    strings = bytearray(b'MGI\0')
    for n in order:
        nodes[n]['off'] = len(strings)
        strings += nodes[n]['name'].encode('latin-1', 'replace') + b'\0'
        while len(strings) % 4: strings += b'\0'
    fc = sum(1 for n in nodes if n['file'] is not None)
    file_off, dir_off = 64, 64 + fc * 32
    str_off = dir_off + len(order) * 24
    data_off = (str_off + len(strings) + 15) & ~15
    out = bytearray(data_off)
    struct.pack_into('<13I', out, 0, 0x2066676D, 0x5A5A0104, 0x10, fc, fc * 32, file_off, len(order), len(order) * 24, dir_off,
                     len(strings), str_off, 1, 0x10000)
    fidx = 0
    for r, n in enumerate(order):
        nd = nodes[n]

        def full(k):
            parts = []
            while k > 0: parts.append(nodes[k]['name']); k = nodes[k]['parent']
            return '\\' + '\\'.join(reversed(parts)) if parts else '\\'
        kids = nd['kids']
        nxt = -1
        if nd['parent'] >= 0:
            sib = nodes[nd['parent']]['kids']; i = sib.index(n)
            nxt = row_of[sib[i + 1]] if i + 1 < len(sib) else -1
        struct.pack_into('<6i', out, dir_off + r * 24, struct.unpack('<i', struct.pack('<I', path_key(full(n))))[0] if nd['dir'] else 0,
                         row_of[nd['parent']] if nd['parent'] >= 0 else -1, row_of[kids[0]] if kids else -1, nxt, nd['off'],
                         -1 if nd['dir'] else fidx)
        if not nd['dir']:
            while len(out) % 16: out.append(0)
            body = files[paths[nd['file']]]
            off = len(out); out += body
            struct.pack_into('<8I', out, file_off + fidx * 32, r, zlib.crc32(body) ^ 0xFFFFFFFF, path_key(full(n)), len(body),
                             len(body), 0, off, 0x12F700)
            fidx += 1
    out[str_off:str_off + len(strings)] = strings
    if not compressed:
        return bytes(out)
    chunks = [zlib.compress(bytes(out[i:i + block])) for i in range(0, len(out), block)]
    head = bytearray(32)
    struct.pack_into('<8I', head, 0, 0, 0xC5735A0F, len(chunks), len(out), 0, block, 0, 0)
    table = bytearray()
    pos = 32 + 12 * len(chunks)
    for c in chunks:
        table += struct.pack('<III', pos, len(c), zlib.crc32(c)); pos += len(c)
    return bytes(head + table + b''.join(chunks))


def wdf_cut(w, objects):
    """The first `objects` objects of a world file (header 0xFF002F00 + 5 words)."""
    if len(w) < 20 or struct.unpack_from('<I', w, 0)[0] != 0xFF002F00:
        return w[:2048]
    pos, n = 20, 0
    while pos + 12 <= len(w) and n < objects:
        marker, count, _ = struct.unpack_from('<III', w, pos)
        if marker != 0xFF012F01: break
        p = pos + 12
        for _ in range(count):
            if p + 16 > len(w): break
            p += 16 + struct.unpack_from('<I', w, p + 12)[0]
        pos = p; n += 1
    return w[:pos]


def ma2map_seeds(srcs, out):
    out = Path(out); out.mkdir(parents=True, exist_ok=True)
    n = 0
    for src in srcs:
        for f in sorted(Path(src).rglob('*.ma2map')):
            try:
                files = mgf_read(f.read_bytes())
            except Exception as e:   # noqa: BLE001
                print('skip %s: %s' % (f.name, e)); continue
            for objs, extra in ((4, 1), (20, 3)):
                small = {'scenario.ini': files.get('scenario.ini', b''), 'world.wdf': wdf_cut(files.get('world.wdf', b''), objs)[:65536]}
                for p in [p for p in files if p not in small][:extra]:
                    small[p] = files[p][:512]
                for comp in (False, True):
                    (out / ('%s_%d%s.ma2map' % (f.stem, objs, '_z' if comp else ''))).write_bytes(mgf_write(small, comp, 1024))
                    n += 1
    print('%d seeds in %s' % (n, out))


if __name__ == '__main__':
    if len(sys.argv) < 4 or sys.argv[1] != 'ma2map':
        raise SystemExit(__doc__)
    ma2map_seeds(sys.argv[3:], sys.argv[2])
