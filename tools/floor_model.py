"""floor_model.py -- optimal-human arrival floor per map x objective mode x team (offline, numpy/scipy).

usage: python floor_model.py TOOLS_DIR NAVCACHE_DIR OUT.csv REC [REC ...]

Each REC (.botrec of a bot match) gives the game type, every team's pilot spawn points (players at kickoff), the
vehicles standing at kickoff (kind, nation, position) and the objectives. The map's height grid is the NavCache file
the game itself built at match start (same grid the runtime planner uses: sf surface height, blk/hblk blocked for
light/heavy bodies, 2 m cells); it is picked automatically as the .navc of that game type whose surface fits the
recorded spawn/vehicle heights best.

Model (shortest TIME, Dijkstra on the 2 m grid, reverse fields from the objective cells):
  walk edges   8-neighbour, onto a free cell (blk for pilot/BattleArmor, hblk for 'Mech/tank), or DOWN onto a steep
               cell (falls do no damage: banks are walked/slid off downhill, never up).
  jet edges    jet 'Mech / BattleArmor: hop from a free cell to a free cell 6-40 m away in 16 directions, rise <= HUP
               (measured best climb per burn), line under start+HUP, only where walking cannot do it (a blocked cell
               under the line or a grade > 0.4). Cost 1.0 s + max(run / air speed, rise / CLIMB m/s). Fuel is NOT a
               state: every hop starts full (optimistic = a floor).
  VTOL         straight line at VTOL_V + takeoff.
  boarding     pilot walks straight to a vehicle of its team at PILOT_V, + BOARD s; or stays on foot.
Speeds (defaults = measured on recordings, scratchpad v27 measure.py, Ill Wind P8/X runs): pilot ground p90 12.1 m/s,
'Mech ground p50 18.7 / per-actor p95 25-33, tank p50 18.7, BattleArmor hop 24.5 m/s horizontal (hops every ~4 s),
'Mech airborne horizontal p50 18.3 / p90 22 (a 'Mech is NOT faster in the air than on foot), climb per burn 'Mech
~24-25 m, BattleArmor ~18 m. Defaults use a brisk 22 m/s for 'Mechs (best bot legs on open ground).
Output: CSV rows per (map, game type, objective, team, class): floor best/median/worst over that team's spawns.
"""
import sys, os, math, struct, csv, glob
import numpy as np
from scipy.sparse import csr_matrix
from scipy.sparse.csgraph import dijkstra

P = dict(PILOT_V=12.0, MECH_V=22.0, TANK_V=20.0, BA_V=24.5, AIR_V=22.0, BA_AIR_V=24.5, VTOL_V=45.0, VTOL_T0=3.0,
         HUP_MECH=24.0, HUP_BA=18.0, CLIMB=8.0, HOP_T0=1.0, BOARD=2.0, STEP=1.5)
for k in list(P):
    if os.environ.get('FLOOR_' + k): P[k] = float(os.environ['FLOOR_' + k])
C = 2.0
R_OBJ = {14: 25.0, 15: 15.0, 16: 150.0, 17: 25.0}


def navc_load(p):
    b = open(p, 'rb').read()
    magic, kl, el, w, h = struct.unpack_from('<5I', b, 0)
    off = 72 + kl + el; n = w * h; out = {'w': w, 'h': h, 'key': b[72:72 + kl].split(b'\0')[0].decode('latin1')}
    for k in ('th', 'sf', 'sh'): out[k] = np.frombuffer(b, np.float32, n, off).reshape(h, w); off += 4 * n
    for k in ('blk', 'hblk', 'water', 'slp'): out[k] = np.frombuffer(b, np.uint8, n, off).reshape(h, w); off += n
    return out


def read_rec(tools, rec):
    sys.path.insert(0, tools); import botrec as B
    L = [None]; got = {}
    def on(st):
        if got.get('obj'): return
        if L[0] is None: L[0] = B.load_layouts(st)
        w = B.Ctx(L[0], st, 0).env()['w']
        if not w or w.time < 0.3: return
        if 'w' not in got:                                    # kickoff: spawns and vehicles
            got['w'] = 1; got['gt'] = w.game_type
            got['spawns'] = [(p.nation, p.pos.x, p.pos.y, p.pos.z) for p in w.players[:w.nplayers] if p.alive and p.kind == 1]
            got['veh'] = [(v.kind, v.nation, v.pos.x, v.pos.y, v.pos.z) for v in w.vehicles[:w.nvehicles] if v.kind in (2, 3, 4, 5)]
        # the objectives as soon as they exist (On the Rocks' core pile is not there at 0.3 s); Snatch It needs its cores
        obj = [(o.kind, o.nation, o.pos.x, o.pos.y, o.pos.z) for o in w.objectives[:w.nobjectives]]
        if obj and (w.game_type != 17 or any(o[0] == 2 for o in obj)): got['obj'] = obj
        elif w.time > 30.0: got['obj'] = obj or [(0, 0, 0.0, 0.0, 0.0)]
    B.replay(rec, on)
    return got


def rec_map(rec):
    """The map the game itself named for this recording: stderr.txt beside stderr.botrec carries
    '[BOT-NAV-CACHE] ... map=<name> mode=<gt>' (the NavCache it built or loaded). None if absent."""
    import re
    p = os.path.join(os.path.dirname(rec), 'stderr.txt')
    if not os.path.exists(p): return None
    with open(p, 'rb') as fh:
        for ln in fh:
            m = re.search(rb'\[BOT-NAV-CACHE\] .*?map=([A-Za-z0-9_]+) mode=(\d+)', ln)
            if m: return m.group(1).decode('latin1').lower(), int(m.group(2))
    return None


def pick_navc(navdir, gt, pts, name=None):
    """The .navc for this match: by the map name the game logged when there is one (a height fit alone mixed up
    On the Rocks / Witch's Cauldron, whose spawns sit on decks), else the best height fit of spawns/vehicles."""
    best = None
    files = glob.glob(os.path.join(navdir, '*_m%d.navc' % gt))
    if name:
        named = [f for f in files if os.path.basename(f).lower() == '%s_m%d.navc' % (name, gt)]
        if named: files = named
        else: print('warning: no %s_m%d.navc in %s -- height fit over the other maps' % (name, gt, navdir), flush=True)
    for f in files:
        g = navc_load(f); err = []
        for (x, y, z) in pts:
            i, j = int(z / C), int(x / C)
            if 0 <= i < g['h'] and 0 <= j < g['w'] and g['sf'][i, j] > -1e8: err.append(abs(g['sf'][i, j] - y))
            else: err.append(99.0)
        e = float(np.median(err)) if err else 99.0
        if best is None or e < best[0]: best = (e, f, g)
    return best


def shift(a, dz, dx, fill):
    o = np.full_like(a, fill); H, W = a.shape
    zs, zd = (slice(dz, H), slice(0, H - dz)) if dz >= 0 else (slice(0, H + dz), slice(-dz, H))
    xs, xd = (slice(dx, W), slice(0, W - dx)) if dx >= 0 else (slice(0, W + dx), slice(-dx, W))
    o[zd, xd] = a[zs, xs]; return o   # o[z,x] = a[z+dz, x+dx]


def build_graph(g, cls):
    H, W = g['h'], g['w']; sf = g['sf'].astype(np.float32); on = sf > -1e8
    free = on & ((g['hblk'] == 0) if cls in ('mech', 'mechjet', 'tank') else (g['blk'] == 0))
    steep = on & ~free & (g['blk'] == 1)
    md = np.zeros_like(sf)
    for dz, dx in ((0, 1), (0, -1), (1, 0), (-1, 0)):
        n = shift(sf, dz, dx, -1e9); ok = n > -1e8; md = np.where(ok, np.maximum(md, np.abs(n - sf)), md)
    steep &= md > 1.0
    v = {'pilot': P['PILOT_V'], 'mech': P['MECH_V'], 'mechjet': P['MECH_V'], 'tank': P['TANK_V'], 'ba': P['BA_V']}[cls]
    idx = np.arange(H * W).reshape(H, W); rows, cols, wts = [], [], []
    src_ok = free | steep
    for dz in (-1, 0, 1):
        for dx in (-1, 0, 1):
            if not dz and not dx: continue
            nf = shift(free, dz, dx, False); ns = shift(steep, dz, dx, False); nh = shift(sf, dz, dx, -1e9)
            ok = src_ok & (nf | (ns & (nh < sf - 0.3)))
            ok &= (nh - sf <= 1.5) | (free & (nh - sf <= P['STEP']))   # never walk UP out of a steep cell; free -> free steps up <= STEP
            # (pass 9: a cliff between two free cells was walked: Ill Wind's 33 m band at 770,1346 -> T2 'Mech floor 29.2 -> 31.7 s)
            a = idx[ok]; rows.append(a); cols.append(a + dz * W + dx)
            wts.append(np.full(a.size, C * math.hypot(dz, dx) / v, np.float32))
    if cls in ('mechjet', 'ba'):
        hup = P['HUP_MECH'] if cls == 'mechjet' else P['HUP_BA']; av = P['AIR_V'] if cls == 'mechjet' else P['BA_AIR_V']
        for k in range(16):
            a = 2 * math.pi * k / 16
            for r in range(6, 41, 4):
                dx, dz = int(round(r * math.cos(a) / C)), int(round(r * math.sin(a) / C))
                th = shift(sf, dz, dx, -1e9); tf = shift(free, dz, dx, False); rise = th - sf
                ok = free & tf & (rise <= hup) & (rise >= -60.0)
                hit = np.zeros_like(free); top = np.full_like(sf, -1e9)
                for fr in (0.25, 0.5, 0.75):
                    m = shift(free, int(round(dz * fr)), int(round(dx * fr)), False); hit |= ~m
                    top = np.maximum(top, shift(sf, int(round(dz * fr)), int(round(dx * fr)), -1e9))
                ok &= (hit | (rise > 0.4 * r)) & (top <= sf + hup)
                s = idx[ok]; rr = np.maximum(rise[ok], 0)
                rows.append(s); cols.append(s + dz * W + dx)
                wts.append((P['HOP_T0'] + np.maximum(r / av, rr / P['CLIMB'])).astype(np.float32))
    r = np.concatenate(rows); c = np.concatenate(cols); w = np.concatenate(wts)
    return csr_matrix((w, (r, c)), shape=(H * W, H * W)), free


def cell_of(g, x, z, free):
    j, i = int(x / C), int(z / C)
    if 0 <= i < g['h'] and 0 <= j < g['w'] and free[i, j]: return i * g['w'] + j
    best = None                                               # nearest free cell within 10 m (spawn pads, hulls)
    for di in range(-5, 6):
        for dj in range(-5, 6):
            ii, jj = i + di, j + dj
            if 0 <= ii < g['h'] and 0 <= jj < g['w'] and free[ii, jj]:
                d = di * di + dj * dj
                if best is None or d < best[0]: best = (d, ii * g['w'] + jj)
    return best[1] if best else None


def targets_for(gt, obj, nat):
    if gt == 17: return [('pile', [(o[2], o[4]) for o in obj if o[0] == 2])]
    if gt == 15:
        t = [(o[2], o[4]) for o in obj if o[0] == 4]
        return [('any_terminal', t)] + [('term_%d,%d' % (x, z), [(x, z)]) for x, z in t]
    if gt == 14: return [('enemy_flag', [(o[2], o[4]) for o in obj if o[0] == 1 and o[1] != nat])]
    if gt == 16: return [('enemy_bld', [(o[2], o[4]) for o in obj if o[0] == 5 and o[1] != nat])]
    return []


KMAP = {2: ('mech', 'mechjet'), 3: ('ba',), 4: ('tank',)}


def main():
    tools, navdir, out = sys.argv[1:4]; recs = sys.argv[4:]
    groups = {}
    for rec in recs:
        d = read_rec(tools, rec)
        if 'gt' not in d: continue
        pts = [(s[1], s[2], s[3]) for s in d['spawns']] + [(v[2], v[3], v[4]) for v in d['veh']]
        nm = rec_map(rec)
        e, f, g = pick_navc(navdir, d['gt'], pts, nm[0] if nm and nm[1] == d['gt'] else None)
        key = (os.path.basename(f), d['gt']); G = groups.setdefault(key, {'g': g, 'fit': e, 'spawns': set(), 'veh': set(), 'obj': d['obj']})
        G['spawns'] |= {(s[0], round(s[1]), round(s[3])) for s in d['spawns']}
        G['veh'] |= {(v[0], v[1], round(v[2]), round(v[4])) for v in d['veh']}
    rows = []
    fh = open(out, 'w', newline='')                      # written row by row: a long run that stops keeps what it computed
    wr = csv.writer(fh); wr.writerow(['navc', 'game_type', 'objective', 'team', 'class', 'spawns', 'best_s', 'median_s', 'worst_s', 'navc_fit_m']); fh.flush()
    for (mapf, gt), G in sorted(groups.items()):
        g = G['g']; R = R_OBJ.get(gt, 25.0); W = g['w']
        nats = sorted({s[0] for s in G['spawns']})
        graphs = {c: build_graph(g, c) for c in ('pilot', 'mech', 'mechjet', 'tank', 'ba')}
        for nat in nats:
            for oname, tl in targets_for(gt, G['obj'], nat):
                if not tl: continue
                fields = {}
                for c, (M, free) in graphs.items():
                    zz, xx = np.nonzero(free)
                    m = np.zeros(free.shape, bool)
                    for (x, z) in tl: m |= (np.hypot(np.arange(g['h'])[:, None] * C + 1 - z, np.arange(W)[None, :] * C + 1 - x) <= R)
                    tg = np.nonzero((m & free).ravel())[0]
                    fields[c] = (dijkstra(M.T.tocsr(), indices=tg, min_only=True), free)
                sp = [s for s in G['spawns'] if s[0] == nat]
                best = {}
                for (n_, sx, sz) in sp:
                    tf, fr = fields['pilot']; c0 = cell_of(g, sx, sz, fr)
                    res = {'pilot': tf[c0] if c0 is not None else math.inf}
                    for (k, vn, vx, vz) in G['veh']:
                        if vn not in (nat, 0): continue
                        walk = math.hypot(vx - sx, vz - sz) / P['PILOT_V'] + P['BOARD']
                        if k == 5:
                            t = walk + P['VTOL_T0'] + min(math.hypot(vx - x, vz - z) for x, z in tl) / P['VTOL_V'] - R / P['VTOL_V']
                            res['vtol'] = min(res.get('vtol', math.inf), t); continue
                        for c in KMAP.get(k, ()):
                            tf, fr = fields[c]; cv = cell_of(g, vx, vz, fr)
                            if cv is None: continue
                            res[c] = min(res.get(c, math.inf), walk + tf[cv])
                    for c, t in res.items(): best.setdefault(c, []).append(t)
                for c, ts in sorted(best.items()):
                    ts = sorted(ts)
                    rows.append([mapf, gt, oname, nat, c, len(ts), round(ts[0], 1), round(ts[len(ts) // 2], 1), round(ts[-1], 1), round(G['fit'], 2)])
                    wr.writerow(rows[-1]); fh.flush()
                    print('%-22s gt%d %-18s T%d %-8s n=%-2d best %6.1f med %6.1f worst %6.1f' % tuple(rows[-1][:9]), flush=True)
    fh.close()


if __name__ == '__main__':
    main()
