"""T1-0 TH-2 state-hash compare: python -I sthcmp.py A.bin B.bin [noise.txt]

Reads two RECOMP_STATE_HASH_FILE dumps ("MA2STH01"), pairs records by game frame, and prints
counts only: frames compared, the first frame where core / .data / RAM differ, the .data blocks
(guest VA) and RAM blocks that ever differ, and when each first did. With a noise file (the
'diverging blocks' list an A==A pair wrote with --write-noise), blocks in it are ignored, so an
A-vs-B gate reads 'new divergence' only.
  --write-noise out.txt   write the blocks that differ in this pair (use on an A==A pair)
  --max-frame N           compare frames <= N only (default all)
"""
import struct, sys

def load(path):
    b = open(path, 'rb').read()
    assert b[:8] == b'MA2STH01', path
    data_lo, nd, nr, rblk, every, _ = struct.unpack_from('<6I', b, 8)
    off = 32
    rec = {}
    size = 8 + 24 + 8 * nd + 8 * nr
    while off + size <= len(b):
        frame, _f = struct.unpack_from('<2I', b, off)
        core, dall, rall = struct.unpack_from('<3Q', b, off + 8)
        d = struct.unpack_from('<%dQ' % nd, b, off + 32)
        r = struct.unpack_from('<%dQ' % nr, b, off + 32 + 8 * nd)
        if frame not in rec:
            rec[frame] = (core, dall, rall, d, r)
        off += size
    return dict(data_lo=data_lo, nd=nd, nr=nr, rblk=rblk, every=every, rec=rec)

def main():
    args = sys.argv[1:]
    out_noise = None; max_frame = None
    if '--write-noise' in args:
        i = args.index('--write-noise'); out_noise = args[i + 1]; del args[i:i + 2]
    if '--max-frame' in args:
        i = args.index('--max-frame'); max_frame = int(args[i + 1]); del args[i:i + 2]
    A = load(args[0]); B = load(args[1])
    noise = set()
    if len(args) > 2:
        noise = set(l.strip() for l in open(args[2]) if l.strip())
    assert (A['data_lo'], A['nd'], A['nr']) == (B['data_lo'], B['nd'], B['nr']), 'layout differs'
    frames = sorted(set(A['rec']) & set(B['rec']))
    if max_frame is not None:
        frames = [f for f in frames if f <= max_frame]
    print('records A=%d B=%d common=%d frames %s..%s every=%d' % (len(A['rec']), len(B['rec']), len(frames),
          frames[0] if frames else '-', frames[-1] if frames else '-', A['every']))
    first = {}
    core_first = None
    eq_core = eq_data = eq_ram = 0
    for f in frames:
        a = A['rec'][f]; b = B['rec'][f]
        if a[0] == b[0]: eq_core += 1
        elif core_first is None: core_first = f
        dd = [i for i in range(A['nd']) if a[3][i] != b[3][i] and ('d%08X' % (A['data_lo'] + i * 4096)) not in noise]
        rr = [i for i in range(A['nr']) if a[4][i] != b[4][i] and ('r%08X' % (i * A['rblk'])) not in noise]
        if not dd: eq_data += 1
        if not rr: eq_ram += 1
        for i in dd:
            first.setdefault('d%08X' % (A['data_lo'] + i * 4096), f)
        for i in rr:
            first.setdefault('r%08X' % (i * A['rblk']), f)
    print('equal: core %d/%d, data %d/%d, ram %d/%d (after noise filter, %d noise blocks)' % (
        eq_core, len(frames), eq_data, len(frames), eq_ram, len(frames), len(noise)))
    print('core first differs at frame', core_first)
    dfirst = sorted((v, k) for k, v in first.items() if k[0] == 'd')
    rfirst = sorted((v, k) for k, v in first.items() if k[0] == 'r')
    print('data blocks ever differing: %d of %d; earliest: %s' % (len(dfirst), A['nd'],
          ' '.join('%s@%d' % (k[1:], v) for v, k in dfirst[:12])))
    print('ram blocks ever differing: %d of %d; earliest: %s' % (len(rfirst), A['nr'],
          ' '.join('%s@%d' % (k[1:], v) for v, k in rfirst[:12])))
    if out_noise:
        with open(out_noise, 'w') as fh:
            for k in sorted(first):
                fh.write(k + '\n')
        print('wrote %d noise blocks to %s' % (len(first), out_noise))

main()
