"""Compare MSVC COFF objects by what they contribute to the link, not by file bytes.

Every non-debug section (code, read-only data, data, unwind, directives) is reduced to its
raw bytes plus its relocations resolved to symbol names, keyed by section name and, for
COMDAT sections, the COMDAT symbol. Timestamps, debug info and section order are ignored,
so two compiles of the same source with the same flags compare equal even from different
directories (unless the code embeds its own path, e.g. __FILE__, which is reported).

  python coffcmp.py a.obj b.obj            -> SAME / DIFF with the differing sections
  import coffcmp; coffcmp.digest(path)     -> {key: (sha1, size)}
"""
import hashlib, struct, sys

SKIP_PREFIX = ('.debug$', '.chks64', '.voltbl', '.gehx', '.gfids', '.giats', '.gljmp')

def _parse(data):
    big = len(data) >= 56 and data[0:2] == b'\0\0' and data[2:4] == b'\xff\xff'
    if big:
        nsec, symptr, nsym = struct.unpack_from('<III', data, 44)
        sechdr, symsize, secnum_fmt = 56, 20, '<i'
    else:
        _, nsec, _, symptr, nsym, optsize, _ = struct.unpack_from('<HHIIIHH', data, 0)
        sechdr, symsize, secnum_fmt = 20 + optsize, 18, '<h'
    strtab = symptr + nsym * symsize
    def cstr(off):
        end = data.index(b'\0', off)
        return data[off:end].decode('latin-1')
    def name8(raw):
        if raw[:4] == b'\0\0\0\0':
            return cstr(strtab + struct.unpack_from('<I', raw, 4)[0])
        return raw.rstrip(b'\0').decode('latin-1')
    syms = []
    i = 0
    while i < nsym:
        off = symptr + i * symsize
        raw = data[off:off + 8]
        value = struct.unpack_from('<I', data, off + 8)[0]
        if big:
            secno = struct.unpack_from('<i', data, off + 12)[0]; sclass, naux = data[off + 18], data[off + 19]
        else:
            secno = struct.unpack_from('<h', data, off + 12)[0]; sclass, naux = data[off + 16], data[off + 17]
        syms.append((name8(raw), value, secno, sclass))
        for _ in range(naux):
            syms.append(None)
        i += 1 + naux
    sections = []
    for s in range(nsec):
        off = sechdr + s * 40
        raw = data[off:off + 8]
        name = raw.rstrip(b'\0').decode('latin-1')
        if name.startswith('/'):
            name = cstr(strtab + int(name[1:]))
        _, _, size, ptr, relptr, _, nrel, _, chars = struct.unpack_from('<IIIIIIHHI', data, off + 8)
        sections.append((name, size, ptr, relptr, nrel, chars))
    return sections, syms

def digest(path, keep_bytes=False):
    data = open(path, 'rb').read()
    sections, syms = _parse(data)
    # COMDAT identity: the first non-section symbol defined in the section.
    comdat_name = {}
    for sym in syms:
        if sym and sym[2] > 0 and sym[2] not in comdat_name and sym[3] != 3:   # not a section symbol (static) name
            comdat_name[sym[2]] = sym[0]
    def symname(index):
        if index >= len(syms) or syms[index] is None:
            return '?%d' % index
        name, value, secno, sclass = syms[index]
        if sclass == 3 and secno > 0:            # static/section symbol: identify by its section's key
            return '%s@%s+%d' % (sections[secno - 1][0], comdat_name.get(secno, ''), value)
        return name
    out, counts = {}, {}
    for idx, (name, size, ptr, relptr, nrel, chars) in enumerate(sections, 1):
        if name.startswith(SKIP_PREFIX):
            continue
        body = data[ptr:ptr + size] if ptr and not (chars & 0x80) else b''   # .bss: size only
        relocs = []
        for r in range(nrel):
            va, symi, typ = struct.unpack_from('<IIH', data, relptr + r * 10)
            relocs.append((va, symname(symi), typ))
        h = hashlib.sha1(body + repr(relocs).encode()).hexdigest()
        # COMDATs are identified by their symbol; anonymous sections sharing a name form a
        # multiset (the compiler may emit them in another order), keyed by content.
        key = name + '|' + ((comdat_name.get(idx) if chars & 0x1000 else None) or h[:12])
        counts[key] = counts.get(key, 0) + 1
        if counts[key] > 1:
            key += '#%d' % counts[key]
        out[key] = (h, size, body if keep_bytes else None)
    return out

def compare(a, b):
    da, db = digest(a, True), digest(b, True)
    diff = sorted(k for k in set(da) | set(db) if (da.get(k) or (0,))[0] != (db.get(k) or (0,))[0])
    return diff, da, db

if __name__ == '__main__':
    diff, da, db = compare(sys.argv[1], sys.argv[2])
    if not diff:
        print('SAME (%d sections)' % len(da)); sys.exit(0)
    print('DIFF %d of %d sections' % (len(diff), len(set(da) | set(db))))
    for k in diff[:40]:
        print('  ', k, 'a:', da.get(k, ('-', '-'))[1], 'b:', db.get(k, ('-', '-'))[1])
    sys.exit(1)
