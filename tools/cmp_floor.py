"""cmp_floor.py FLOORTOOLS TOOLS NAVDIR FLOOR.csv OUTDIR CELL...: bot first ground arrival per side vs floor (best ground class, median spawn)."""
import sys, os, csv, json, glob
sys.path.insert(0, sys.argv[1]); import floor_model as F
tools, navdir, fcsv, outdir = sys.argv[2:6]
fl = {}
for r in csv.DictReader(open(fcsv)):
    if r['class'] in ('vtol', 'pilot') or r['objective'] not in ('pile', 'any_terminal', 'enemy_flag', 'enemy_bld'): continue
    k = (r['navc'], int(r['team'])); fl[k] = min(fl.get(k, 1e9), float(r['median_s']))
print('%-8s %-20s | %6s %6s %6s | %6s %6s %6s | %5s %6s | %s' % ('cell', 'map', 'flT1', 'botT1', 'lossT1', 'flT2', 'botT2', 'lossT2', 'flGap', 'botGap', 'excess'))
NV = {}
for cell in sorted(sys.argv[6:], key=lambda c: (not os.path.exists(os.path.join(os.environ['TEMP'], 'ma2-mcp', 'game-' + c, 'stderr.botrec')), c)):
    js = os.path.join(outdir, cell + '.json')
    if not os.path.exists(js): continue
    j = json.load(open(js)); rec = os.path.join(os.environ['TEMP'], 'ma2-mcp', 'game-' + cell, 'stderr.botrec')
    key = cell.split('_', 1)[1][:2]                     # '81a1' -> '81': mode + map, shared with other prefixes' cells
    if os.path.exists(rec):
        nm = F.rec_map(rec)
        if nm: nv = '%s_m%d.navc' % nm
        else:
            d = F.read_rec(tools, rec); pts = [(s[1], s[2], s[3]) for s in d['spawns']] + [(v[2], v[3], v[4]) for v in d['veh']]
            nv = os.path.basename(F.pick_navc(navdir, d['gt'], pts)[1])
        NV[key] = nv
    elif key in NV: nv = NV[key]
    else: continue
    first = {}
    for nat, s in j['sides'].items():
        a = sorted(b['arr'] for b in s['bots'] if b.get('arr') is not None and b.get('kind') != 'vtol')
        first[int(nat)] = a[0] if a else None
    f1, f2 = fl.get((nv, 1)), fl.get((nv, 2)); b1, b2 = first.get(1), first.get(2)
    def sb(a, b): return '%6.1f' % (a - b) if a is not None and b is not None else '     -'
    exc = (b2 - b1) - (f2 - f1) if None not in (b1, b2, f1, f2) else None
    print('%-8s %-20s | %6s %6s %s | %6s %6s %s | %5.1f %s | %s' % (cell, nv, f1, b1, sb(b1, f1), f2, b2, sb(b2, f2), (f2 or 0) - (f1 or 0), sb(b2, b1), '%+.1f' % exc if exc is not None else '-'), flush=True)
