"""Whole-game A/B comparison: does configuration B play like A, or better?

    py -3.13 tools/gate.py compare --a DIR [--a-env K=V ...] [--a-label off]
                                   --b DIR [--b-env K=V ...] [--b-label on]
                                   [--scenarios menus,campaign,bots,bots4] [--runs 3] [--seconds 150]
                                   [--bot-map FILE] [--mission-map FILE] [--saves-seed DIR] [--locks DIR] [--out DIR]

(also `py -3.13 tools/compare.py ...`). A configuration is an installed game folder, environment switches
(RECOMP_* only) and a label. A and B may be the same folder with different switches.

For each scenario the tool runs one warm-up launch with A (shader and navigation caches are built then; it is not
counted), then A and B alternately (A B A B ...) --runs times each, every launch hidden through tools/game_run.py,
one game at a time, waiting for a free machine-wide game slot. After the scenario's start marker and a settle time,
it measures --seconds of play from the game's own log, then closes the game.

Scenarios (each needs what is in brackets):
  menus     the title screen, then the main menu with the cursor moving left and right (UI sounds, menu music)
  campaign  a campaign mission copy, --quick-test, the player walking and turning [--mission-map]
  bots      a bot match, Team Destruction, 4 against 4 with the human, --quick-test [--bot-map]
  bots2     a bot match, Team Destruction, 2 against 2, --quick-test [--bot-map] (the feature lanes' switch-off check)
  bots4     bots, with the game held to 4 logical CPUs (RECOMP_AFFINITY=55): the weak 4-core PC [--bot-map]

Measures per launch (RECOMP_PERF and RECOMP_AUDIO_STATS are switched on in both A and B):
  frame time  [PERF-PACING] every 5 s: median, p99 (both frame-weighted over the windows), worst frame, frames over
              33.3 ms; fps from [PERF]
  audio       XAudio2 underruns, stalls and dropped blocks ([XA2] counters, change over the window); GP/EP DSP time
              ([APU-TIME])
  health      [CRASH] / [HANG] lines, the game exiting before it was closed (crash) or not closing when asked (hang);
              [HEALTH] why=underrun/resync lines are counted but not judged (printed once per session)
  bots        the match's .botrec through tools/botrec.py, over all players: mean speed, share of time moving and
              firing, deaths, damage taken and objective changes per minute
  machine     how busy the whole PC was during the window (other work on a PC in use adds noise); a launch with the
              PC busier than --max-busy (0.7) is run again, up to --retries (2) times, and the busy one is kept aside

Verdict per scenario (A and B values are the medians over their launches):
  FAIL    a crash or hang in B; B has more underruns or [CRASH]/[HANG] lines than A; B's median or p99 frame time more than 3% worse than A's
          and outside A's own launch-to-launch range; a bot statistic outside its band
  NOISY   B's frame time more than 3% worse, but inside the range A itself showed: run more launches (--runs)
  BETTER  no FAIL, and B clearly better: frame time median or p99 at least 3% better and outside A's range, or fewer
          underruns (A had some)
  PASS    otherwise (B is no worse than A)
Bot statistic band: B's median must lie inside [A min - 20% of |A median|, A max + 20% of |A median|] (bot matches are
not deterministic; three launches give a rough band, five or more a better one).

Results: <out>/compare-<A>-vs-<B>-<time>.json and .md, the launches' logs and recordings in <out>/runs/.
--rejudge <json> recomputes the verdicts and the .md of a result file (after a change of the rules).
Exit code 0 when no scenario FAILs, 1 otherwise.
"""
import argparse, ctypes, json, os, re, shutil, statistics, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import game_run  # noqa: E402

START = r'quick test: in the match/mission'
SCENARIOS = {
    'menus': {'args': ['--skip-intro'], 'marker': None, 'boot': 30, 'pre': ['enter'], 'drive': 'menus'},
    'campaign': {'args': ['--quick-test'], 'map': 'mission', 'marker': START, 'drive': 'walk'},
    'bots': {'args': ['--quick-test', '--mode', 'TeamDestruction', '--bots', '3v4', '--skill', '3'], 'map': 'bot',
             'marker': START, 'drive': None, 'botrec': True},
    'bots2': {'args': ['--quick-test', '--mode', 'TeamDestruction', '--bots', '2v2', '--skill', '3'], 'map': 'bot',
              'marker': START, 'drive': None, 'botrec': True},
    'bots4': {'args': ['--quick-test', '--mode', 'TeamDestruction', '--bots', '3v4', '--skill', '3'], 'map': 'bot',
              'marker': START, 'drive': None, 'botrec': True, 'env': {'RECOMP_AFFINITY': '55'}},
}
MEASURE_ENV = {'RECOMP_PERF': '1', 'RECOMP_AUDIO_STATS': '1', 'RECOMP_MUTE_IN_BACKGROUND': '0',
               'RECOMP_PAUSE_ON_FOCUS_LOSS': '0'}
TOL = 0.03          # frame time tolerance
BAND = 0.20         # bot statistic band, share of |A median|


def log(*a):
    print(time.strftime('%H:%M:%S'), *a, flush=True)


# ---------------------------------------------------------------------------------------------- machine load
class _Times:
    def __init__(self):
        self.k = ctypes.windll.kernel32 if os.name == 'nt' else None

    def now(self):
        if not self.k:
            return (0, 1)
        i, k, u = ctypes.c_uint64(), ctypes.c_uint64(), ctypes.c_uint64()
        self.k.GetSystemTimes(ctypes.byref(i), ctypes.byref(k), ctypes.byref(u))
        return i.value, k.value + u.value


def busy(a, b):
    return round(1 - (b[0] - a[0]) / max(1, b[1] - a[1]), 3)


# ---------------------------------------------------------------------------------------------- log parsing
NUM = r'([-\d.]+)'


def parse_window(text):
    """Metrics from the log text of the measured window."""
    m = {}
    pace = [tuple(float(x) for x in g) for g in re.findall(
        r'\[PERF-PACING\] (\d+) frames; median ' + NUM + r' ms; p95 ' + NUM + r' ms; p99 ' + NUM + r' ms; max ' + NUM +
        r' ms; over 16.7 ms (\d+); over 33.3 ms (\d+)', text)]
    fps = [float(x) for x in re.findall(r'\[PERF\] ' + NUM + ' fps', text)]
    if pace:
        n = sum(p[0] for p in pace)
        m['windows'] = len(pace)
        m['frames'] = int(n)
        m['median_ms'] = round(sum(p[0] * p[1] for p in pace) / n, 3)
        m['p99_ms'] = round(sum(p[0] * p[3] for p in pace) / n, 3)
        m['worst_ms'] = round(max(p[4] for p in pace), 1)
        m['over_33ms'] = int(sum(p[6] for p in pace))
    if fps:
        m['fps'] = round(statistics.fmean(fps), 2)
    xa = [{k: int(v) for k, v in re.findall(r'([\w-]+)=(\d+)', l)} for l in re.findall(r'\[XA2\] submitted=.*', text)]
    m['xa2_lines'] = len(xa)
    apu = re.findall(r'\[APU-TIME\] ' + NUM + r' s: (\d+) frames \((\d+)% of real time\); VP ' + NUM +
                     r' ms .*?GP ' + NUM + r' ms, EP ' + NUM + ' ms', text)
    if apu:
        wall = sum(float(a[0]) for a in apu)
        m['gp_ms_per_s'] = round(sum(float(a[4]) for a in apu) / wall, 1)
        m['ep_ms_per_s'] = round(sum(float(a[5]) for a in apu) / wall, 1)
        m['vp_ms_per_s'] = round(sum(float(a[3]) for a in apu) / wall, 1)
        m['apu_realtime_pct_min'] = min(int(a[2]) for a in apu)
    voices = [int(v) for v in re.findall(r'voices/frame, max (\d+)\)', text)]
    if voices:
        m['voices_max'] = max(voices)
    m['health_warn'] = len(re.findall(r'\[HEALTH\][^\n]*why=(?:underrun|resync)', text))
    m['crash_lines'] = len(re.findall(r'^\[(?:CRASH|HANG)\]', text, re.M))
    return m, xa


def xa_delta(before, during):
    """Counter change over the window: the last [XA2] line before it (or the first in it) to the last in it."""
    rows = ([before[-1]] if before else []) + during
    if len(rows) < 2:
        return {}
    a, b = rows[0], rows[-1]
    return {k: b.get(k, 0) - a.get(k, 0) for k in ('underruns', 'stalls', 'dropped', 'backpressure', 'reopens')}


# ---------------------------------------------------------------------------------------------- bot recordings
def botrec_stats(path):
    """Match statistics from a .botrec (tools/botrec.py), over every player the world view lists (bots and humans):
    mean speed while alive, share of alive time moving (> 1 m/s) and firing, deaths, damage taken (hit points lost)
    and objective state changes (captures, pick-ups), per minute of recorded game time."""
    import botrec
    L = [None]
    acc = {'n': 0, 'speed': 0.0, 'moving': 0, 'firing': 0, 'deaths': 0, 'damage': 0.0, 'objective_changes': 0,
           't0': None, 't1': None, 'prev': {}, 'obj': None}

    def f(st):
        wb = st.blobs.get((1, botrec.GLOBAL))
        if not wb:
            return
        if L[0] is None:
            L[0] = botrec.load_layouts(st)
        w = botrec.View(L[0].types['Ma2World'], wb)
        acc['t0'] = st.t if acc['t0'] is None else acc['t0']
        acc['t1'] = st.t
        prev, cur = acc['prev'], {}
        for j in range(w.nplayers):
            v = w.players[j]
            alive, hp = bool(v.alive), float(v.hp)
            cur[v.player] = (alive, hp)
            if v.player in prev:
                pa, php = prev[v.player]
                if pa and not alive:
                    acc['deaths'] += 1
                elif pa and alive and hp < php:
                    acc['damage'] += php - hp
            if alive:
                sp = (v.vel.x ** 2 + v.vel.z ** 2) ** 0.5
                acc['n'] += 1
                acc['speed'] += sp
                acc['moving'] += sp > 1.0
                acc['firing'] += bool(v.firing)
        acc['prev'] = cur
        obj = tuple((w.objectives[k].state, w.objectives[k].carrier) for k in range(w.nobjectives))
        if acc['obj'] is not None and obj != acc['obj']:
            acc['objective_changes'] += sum(x != y for x, y in zip(obj, acc['obj']))
        acc['obj'] = obj
    botrec.replay(str(path), f)
    span = (acc['t1'] or 0) - (acc['t0'] or 0)
    per_min = 60.0 / span if span > 0 else 0.0
    n = max(1, acc['n'])
    return {'span_s': round(span, 1), 'speed': round(acc['speed'] / n, 3), 'moving_share': round(acc['moving'] / n, 3),
            'firing_share': round(acc['firing'] / n, 3), 'deaths_per_min': round(acc['deaths'] * per_min, 2),
            'damage_per_min': round(acc['damage'] * per_min, 1),
            'objective_changes_per_min': round(acc['objective_changes'] * per_min, 2)}


# ---------------------------------------------------------------------------------------------- one launch
def drive_tick(g, kind, t):
    if kind == 'menus':                  # the main menu is a row: two steps right, two steps left, ...
        if int(t) % 5 == 0:
            g.key('right' if int(t) % 20 < 10 else 'left')
    elif kind == 'walk':
        phase = int(t) % 20
        if phase == 0:
            g.key('w', 'down')
        elif phase == 6:
            g.key('w', 'up')
        elif phase in (8, 9, 10):
            g.mouse(120, 0)
        elif phase == 12:
            g.key('s', 'down')
        elif phase == 15:
            g.key('s', 'up')


def one_run(a, cfg, scn_name, idx, role, out, saves_seed):
    scn = SCENARIOS[scn_name]
    name = '%s-%02d-%s' % (scn_name, idx, role)
    run_dir = out / 'runs' / name
    env = dict(MEASURE_ENV)
    env.update(scn.get('env', {}))
    env.update(cfg['env'])
    saves = out / 'saves'           # one save folder for the session, like the developer launcher's
    if not saves.exists():
        if saves_seed:
            shutil.copytree(saves_seed, saves)
        saves.mkdir(parents=True, exist_ok=True)
    g = game_run.Game(cfg['dir'], run_dir, locks=a.locks, env=env, user_dir=out / 'user', saves=saves,
                      frame_limit=a.frame_limit, low=a.low, say=log)
    scenario = {'bot': a.bot_map, 'mission': a.mission_map}.get(scn.get('map'))
    rec = {'run': name, 'scenario': scn_name, 'config': cfg['label'], 'role': role, 'env': env}
    t_launch = time.time()
    g.launch(scn['args'], scenario)
    rec['pid'] = g.proc.pid
    times = _Times()
    try:
        if scn['marker']:
            if not g.wait_line(scn['marker'], a.load_timeout):
                rec['error'] = 'no start marker in %d s' % a.load_timeout if g.running() else 'exited while loading'
                rec['crash'] = not g.running()
                return rec
            rec['load_s'] = round(time.monotonic() - g.t0, 1)   # from the game's start, not the slot wait
            settle = a.settle
        else:
            settle = scn['boot']
        end = time.monotonic() + settle
        while time.monotonic() < end and g.running():
            time.sleep(0.5)
        for k in scn.get('pre', []):     # menus: leave the title screen for the main menu
            g.key(k)
            time.sleep(8)
        if not g.running():
            rec['error'], rec['crash'] = 'exited before the window', True
            return rec
        before_text = g.text()
        off = len(before_text)
        s0, c0 = times.now(), time.monotonic()
        t = 0.0
        while t < a.seconds and g.running():
            if scn['drive']:
                drive_tick(g, scn['drive'], t)
            time.sleep(1.0)
            t = time.monotonic() - c0
        rec['window_s'] = round(t, 1)
        rec['machine_busy'] = busy(s0, times.now())
        full = g.text()
        rec['crash'] = not g.running()
        if rec['crash']:
            rec['error'] = 'the game exited during the window'
    finally:
        if scn.get('drive') == 'walk' and g.running():
            g.key('w', 'up')
        q = g.quit()
        rec['quit'] = q
        if q['killed']:
            rec['hang'] = True
    window = full[off:]
    m, xa_in = parse_window(window)
    _, xa_before = parse_window(before_text)
    m.update({k: v for k, v in xa_delta(xa_before, xa_in).items()})
    rec.update(m)
    rec['native_loaded'] = bool(re.search(r'\[APU-NATIVE\] loaded', full))
    health = re.findall(r'\[HEALTH\][^\n]*', full)
    if health:   # the audio thread plan at the end: self-protection promotions and latch (1.1.6 SelfGuard)
        rec['audio_plan'] = ' '.join(re.findall(r'(?:plan|promos|boosts|latched)=\S+', health[-1])[:4])
    if scn.get('botrec'):
        # The recording is named after the game's log: <run>/stderr.botrec here (else the per-user Logs folder).
        logs = out / 'user' / 'appdata' / 'MechAssault2' / 'Logs'
        recs = [p for p in list(run_dir.glob('*.botrec')) + list(logs.glob('*.botrec')) if p.stat().st_mtime >= t_launch - 1]
        if recs:
            src = max(recs, key=lambda p: p.stat().st_mtime)
            dst = run_dir / src.name
            if src != dst:
                shutil.copy2(src, dst)
            try:
                rec['bots'] = botrec_stats(dst)
            except Exception as e:   # a damaged or partial recording: say so, do not stop the comparison
                rec['bots_error'] = '%s: %s' % (type(e).__name__, e)
        else:
            rec['bots_error'] = 'no .botrec'
    return rec


# ---------------------------------------------------------------------------------------------- verdicts
def med(rows, key):
    v = [r[key] for r in rows if isinstance(r.get(key), (int, float))]
    return statistics.median(v) if v else None


def rng(rows, key):
    v = [r[key] for r in rows if isinstance(r.get(key), (int, float))]
    return (min(v), max(v)) if v else (None, None)


def verdict(A, B):
    why, better = [], []
    status = 'PASS'
    if any(r.get('crash') or r.get('hang') or r.get('error') for r in B):
        return 'FAIL', ['B: crash, hang or no start in %d of %d launches' %
                        (sum(bool(r.get('crash') or r.get('hang') or r.get('error')) for r in B), len(B))], []
    if not A or not B:
        return 'FAIL', ['no complete launches'], []
    ua, ub = sum(r.get('underruns', 0) for r in A), sum(r.get('underruns', 0) for r in B)
    if ub > ua:
        status = 'FAIL'
        why.append('underruns B %d > A %d' % (ub, ua))
    elif ub < ua:
        better.append('underruns B %d < A %d' % (ub, ua))
    # [HEALTH] why=underrun/resync is printed once per session (the first one), often while loading, so it is
    # reported but not judged; the underrun counters above are. [CRASH]/[HANG] lines are judged.
    if sum(r.get('crash_lines', 0) for r in B) > sum(r.get('crash_lines', 0) for r in A):
        status = 'FAIL'
        why.append('more [CRASH]/[HANG] lines in B')
    for key in ('median_ms', 'p99_ms'):
        a, b = med(A, key), med(B, key)
        if a is None or b is None:
            continue
        lo, hi = rng(A, key)
        if b > a * (1 + TOL):
            if b > hi:
                status = 'FAIL'
                why.append('%s B %.3f > A %.3f by %.1f%% (A range %.3f-%.3f)' % (key, b, a, 100 * (b / a - 1), lo, hi))
            else:
                if status == 'PASS':
                    status = 'NOISY'
                why.append('%s B %.3f > A %.3f by %.1f%%, inside A range %.3f-%.3f' % (key, b, a, 100 * (b / a - 1), lo, hi))
        elif b < a * (1 - TOL) and b < lo:
            better.append('%s B %.3f < A %.3f (%.1f%%)' % (key, b, a, 100 * (b / a - 1)))
    if A[0].get('bots') is not None or any('bots' in r for r in A):
        keys = sorted({k for r in A + B for k in (r.get('bots') or {}) if k != 'span_s'})
        for k in keys:
            av = [r['bots'][k] for r in A if r.get('bots') and k in r['bots']]
            bv = [r['bots'][k] for r in B if r.get('bots') and k in r['bots']]
            if not av or not bv:
                continue
            am, bm = statistics.median(av), statistics.median(bv)
            lo, hi = min(av) - BAND * abs(am), max(av) + BAND * abs(am)
            if not lo <= bm <= hi:
                status = 'FAIL'
                why.append('bots %s B %.3f outside band %.3f..%.3f' % (k, bm, lo, hi))
    if status == 'PASS' and better:
        status = 'BETTER'
    return status, why, better


def summarize(rows):
    keys = ('fps', 'median_ms', 'p99_ms', 'worst_ms', 'over_33ms', 'underruns', 'stalls', 'gp_ms_per_s', 'ep_ms_per_s',
            'machine_busy', 'load_s', 'voices_max', 'apu_realtime_pct_min')
    s = {k: med(rows, k) for k in keys}
    s['underruns_total'] = sum(r.get('underruns', 0) for r in rows)
    s['launches'] = len(rows)
    s['failed'] = sum(bool(r.get('crash') or r.get('hang') or r.get('error')) for r in rows)
    bots = [r['bots'] for r in rows if r.get('bots')]
    if bots:
        s['bots'] = {k: statistics.median([b[k] for b in bots if k in b]) for k in bots[0]}
    return s


def fmt(v, nd=2):
    return '-' if v is None else ('%.*f' % (nd, v) if isinstance(v, float) else str(v))


def write(out, res):
    stem = out / ('compare-%s-vs-%s-%s' % (res['a']['label'], res['b']['label'], res['stamp']))
    stem.with_suffix('.json').write_text(json.dumps(res, indent=1), encoding='utf-8')
    md = ['# Compare %s (A) vs %s (B): %s' % (res['a']['label'], res['b']['label'], res['result'].upper()), '',
          'A: `%s` %s' % (res['a']['dir'], ' '.join('%s=%s' % kv for kv in res['a']['env'].items()) or '(no switches)'),
          '', 'B: `%s` %s' % (res['b']['dir'], ' '.join('%s=%s' % kv for kv in res['b']['env'].items()) or '(no switches)'),
          '', '%d launches per side and scenario, %d s measured each, frame limit %d; started %s, wall time %.0f min.' % (
              res['runs'], res['seconds'], res['frame_limit'], res['started'], res['wall_s'] / 60), '',
          '| Scenario | Side | fps | median ms | p99 ms | worst ms | >33 ms | underruns | GP ms/s | busy | verdict |',
          '|:--|:--|--:|--:|--:|--:|--:|--:|--:|--:|:--|']
    for sc in res['scenarios']:
        for side in ('A', 'B'):
            s = sc[side]
            md.append('| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |' % (
                sc['name'] if side == 'A' else '', side, fmt(s['fps'], 1), fmt(s['median_ms'], 3), fmt(s['p99_ms'], 3),
                fmt(s['worst_ms'], 1), fmt(s['over_33ms'], 0), s['underruns_total'], fmt(s['gp_ms_per_s'], 1),
                fmt(s['machine_busy'], 2), sc['verdict'] if side == 'A' else ''))
    for sc in res['scenarios']:
        notes = sc['why'] + ['better: ' + b for b in sc['better']]
        if sc['A'].get('bots') or sc['B'].get('bots'):
            notes.append('bots A %s' % json.dumps(sc['A'].get('bots')))
            notes.append('bots B %s' % json.dumps(sc['B'].get('bots')))
        if notes:
            md += ['', '**%s**: ' % sc['name'] + '; '.join(notes)]
    md += ['', 'Values are medians over the launches; underruns are totals. Per-launch numbers are in the JSON.']
    stem.with_suffix('.md').write_text('\n'.join(md) + '\n', encoding='utf-8')
    return stem


def judge(sc):
    ra = [r for r in sc['launches'] if r['role'] == 'A' and not r.get('error')]
    rb = [r for r in sc['launches'] if r['role'] == 'B']
    sc['A'], sc['B'] = summarize(ra), summarize([r for r in rb if not r.get('error')])
    sc['verdict'], sc['why'], sc['better'] = verdict(ra, rb)


def rejudge(path):
    res = json.loads(path.read_text(encoding='utf-8'))
    for sc in res['scenarios']:
        judge(sc)
        log('%s: %s %s' % (sc['name'], sc['verdict'], '; '.join(sc['why'] + sc['better'])))
    res['result'] = 'fail' if any(s['verdict'] == 'FAIL' for s in res['scenarios']) else 'pass'
    stem = write(path.parent, res)
    log('%s -> %s.json / .md' % (res['result'].upper(), stem))
    return 0 if res['result'] == 'pass' else 1


def config(path, envs, label):
    env = {}
    for e in envs or []:
        k, _, v = e.partition('=')
        if not k.startswith('RECOMP_'):
            raise SystemExit('only RECOMP_* switches belong in a configuration: %s' % e)
        env[k] = v
    p = Path(path).resolve()
    if not (p / game_run.EXE).exists():
        raise SystemExit('no %s in %s' % (game_run.EXE, p))
    return {'dir': str(p), 'env': env, 'label': label}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for s in ('a', 'b'):
        ap.add_argument('--' + s, required=True, help='installed game folder of configuration %s' % s.upper())
        ap.add_argument('--%s-env' % s, action='append', help='RECOMP_*=value switch (repeat)')
        ap.add_argument('--%s-label' % s, default=s.upper())
    ap.add_argument('--scenarios', default='menus,campaign,bots,bots4')
    ap.add_argument('--runs', type=int, default=3, help='launches per side and scenario (default 3)')
    ap.add_argument('--seconds', type=int, default=150, help='measured seconds per launch (default 150)')
    ap.add_argument('--settle', type=int, default=10, help='seconds after the start marker before measuring')
    ap.add_argument('--load-timeout', type=int, default=240)
    ap.add_argument('--frame-limit', type=int, default=144)
    ap.add_argument('--no-warmup', action='store_true')
    ap.add_argument('--bot-map', help='.ma2map for the bot match scenarios')
    ap.add_argument('--mission-map', help='.ma2map campaign mission copy for the campaign scenario')
    ap.add_argument('--saves-seed', help='save folder copied once into <out>/saves, which every launch uses (default: an empty one)')
    ap.add_argument('--locks', help='the machine-wide game slot folder (default %%MA2_GAME_LOCKS%%)')
    ap.add_argument('--out', help='results, logs, recordings (default %%MA2_GATE_OUT%%\\compare or %%SystemDrive%%\\MA2Gate\\compare)')
    ap.add_argument('--low', action='store_true', help='run the game at below-normal priority')
    ap.add_argument('--max-busy', type=float, default=0.7,
                    help='a launch during which the whole PC was busier than this (0-1) is run again (default 0.7)')
    ap.add_argument('--retries', type=int, default=2, help='how often a too-busy launch is run again (default 2)')
    ap.add_argument('--rejudge', metavar='JSON', help='recompute the verdicts and the .md of an earlier result file')
    if argv is None:
        argv = sys.argv[1:]
    if '--rejudge' in argv:
        return rejudge(Path(argv[argv.index('--rejudge') + 1]))
    a = ap.parse_args(argv)
    game_run.lock_dir(a.locks)
    A = config(a.a, a.a_env, a.a_label)
    B = config(a.b, a.b_env, a.b_label)
    for lab in (A['label'], B['label']):
        if not re.fullmatch(r'[\w.-]{1,40}', lab):
            raise SystemExit('labels are letters, digits, . _ -: %r' % lab)
    out = Path(a.out) if a.out else Path(os.environ.get('MA2_GATE_OUT') or
                                         (os.environ.get('SystemDrive', 'C:') + '\\MA2Gate')) / 'compare'
    out.mkdir(parents=True, exist_ok=True)
    names = [s.strip() for s in a.scenarios.split(',') if s.strip()]
    for n in names:
        if n not in SCENARIOS:
            raise SystemExit('unknown scenario %r (%s)' % (n, ', '.join(SCENARIOS)))
        need = SCENARIOS[n].get('map')
        if need and not getattr(a, need + '_map'):
            raise SystemExit('scenario %s needs --%s-map' % (n, need))
    res = {'a': A, 'b': B, 'runs': a.runs, 'seconds': a.seconds, 'frame_limit': a.frame_limit,
           'started': time.strftime('%Y-%m-%d %H:%M:%S'), 'stamp': time.strftime('%Y%m%d-%H%M%S'), 'scenarios': []}
    t0 = time.time()
    for n in names:
        sc = {'name': n, 'launches': []}
        log('scenario %s' % n)
        if not a.no_warmup:
            r = one_run(a, A, n, 0, 'warmup', out, a.saves_seed)
            log('  warm-up: %s' % (r.get('error') or 'ok'))
            sc['warmup'] = r
        for i in range(1, a.runs + 1):
            for role, cfg in (('A', A), ('B', B)):
                for attempt in range(a.retries + 1):
                    r = one_run(a, cfg, n, i, role, out, a.saves_seed)
                    if (r.get('machine_busy') or 0) <= a.max_busy or attempt == a.retries:
                        break
                    log('  %s %d: the PC was %.0f%% busy (other work): launch again' % (role, i, 100 * r['machine_busy']))
                    sc.setdefault('discarded', []).append(r)
                sc['launches'].append(r)
                log('  %s %d: fps %s median %s p99 %s underruns %s GP %s ms/s busy %s %s' % (
                    role, i, r.get('fps'), r.get('median_ms'), r.get('p99_ms'), r.get('underruns'),
                    r.get('gp_ms_per_s'), r.get('machine_busy'), r.get('error') or ''))
        judge(sc)
        log('  verdict %s %s' % (sc['verdict'], '; '.join(sc['why'] + sc['better'])))
        res['scenarios'].append(sc)
        res['wall_s'] = round(time.time() - t0, 1)
        res['result'] = 'fail' if any(s['verdict'] == 'FAIL' for s in res['scenarios']) else 'pass'
        stem = write(out, res)
    log('%s -> %s.json / .md' % (res['result'].upper(), stem))
    return 0 if res['result'] == 'pass' else 1


if __name__ == '__main__':
    sys.exit(main())
