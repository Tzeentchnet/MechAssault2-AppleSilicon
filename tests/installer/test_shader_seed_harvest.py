"""1.2.2 shader seed: the install step's harvest, streaming build and wall-clock budget (kit/installer/shader_seed.py).

No game is started: a fake process writes the game's harvest log lines and shader sources on a fake clock; a fake compiler
returns DXBC-shaped bytes. Run: py -3.13 -B test_shader_seed_harvest.py
"""
import isolate  # noqa: F401  (own LOCALAPPDATA, closed relay port: first, like every installer suite)
import json, os, sys, tempfile, threading, time, unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'kit' / 'installer'))
import shader_seed as ss  # noqa: E402


class Clock:
    def __init__(self): self.t = 1000.0; self.lock = threading.Lock()
    def __call__(self):
        with self.lock: return self.t
    def sleep(self, s):
        time.sleep(0.0005)
        with self.lock: self.t += s


class FakeCompiler:
    def __init__(self, fail=False, boom=False): self.fail, self.boom, self.n = fail, boom, 0
    def compile(self, source, entry, profile):
        if self.boom: raise RuntimeError('boom')
        self.n += 1
        return (None, 'bad') if self.fail else (b'DXBC' + b'\0' * 28 + source[:8], '')


def write_src(src_dir, i):
    source = ('float4 main() : SV_Target { return %d; }' % i).encode()
    entry, profile = 'main', 'ps_5_0'
    key = ss.key_of(source, entry, profile)
    Path(src_dir).mkdir(parents=True, exist_ok=True)
    (Path(src_dir) / (ss.cache_name(key) + '.src')).write_bytes(ss.SRC_MAGIC + b'main ps_5_0\n' + source)
    return key


class FakeProc:
    """events: [(seconds after launch, log line or None, number of sources to write or 0)]; then it exits with `code` (None:
    runs until killed)."""
    def __init__(self, clock, lf, src, events, code=0, end_at=None, first=0):
        self.clock, self.lf, self.src, self.events, self.code = clock, lf, src, list(events), code
        self.t0, self.end_at, self.next_src, self.killed, self.pid, self.rc = clock(), end_at, first, False, 4242, None

    def _run(self):
        now = self.clock() - self.t0
        while self.events and self.events[0][0] <= now:
            _, line, nsrc = self.events.pop(0)
            for _ in range(nsrc): write_src(self.src, self.next_src); self.next_src += 1
            if line: self.lf.write((line + '\n').encode()); self.lf.flush()
        if self.rc is None and not self.events and self.end_at is not None and now >= self.end_at: self.rc = self.code

    def poll(self):
        if self.killed: return -9
        self._run(); return self.rc

    def kill(self): self.killed = True
    def wait(self, t=None): return self.rc


def level(n, name, kind='mission', idx=None):
    return "[SEED-HARVEST] level load %d: '%s' (%s %d), %d s into the harvest" % (n, name, kind, n - 1 if idx is None else idx, n * 3)


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(); root = Path(self.tmp.name)
        self.dest, self.work, self.kernel = root / 'game', root / 'work', root / 'kernel'
        (self.dest / 'pc_assets').mkdir(parents=True); (self.dest / 'game_files').mkdir()
        (self.dest / 'MechAssault 2.exe').write_bytes(b'MZ'); (self.dest / 'game_files' / 'ma2.xbe').write_bytes(b'XBEH')
        self.kernel.mkdir()
        for n in ss.TRANSLATOR_FILES: (self.kernel / n).write_text(n)
        self.clock = Clock(); self.cmds = []; self.logs = []
        os.environ.pop('MA2_SHADER_SEED', None)

    def tearDown(self): self.tmp.cleanup()

    def launcher(self, scripts):
        """scripts: one dict per launch: FakeProc kwargs (events, code, end_at)."""
        it = iter(scripts)
        def launch(cmd, env, cwd, lf):
            self.cmds.append(cmd); self.env = env
            kw = next(it)
            return FakeProc(self.clock, lf, Path(env['RECOMP_SHADER_HARVEST']), first=1000 * len(self.cmds), **kw)
        return launch

    def seed(self, scripts, compiler=None, budget=300, windows=lambda pid: [], **kw):
        return ss.make_seed(self.dest, self.work, self.kernel, log=self.logs.append, launch=self.launcher(scripts),
                            compiler=compiler or FakeCompiler(), budget=budget, clock=self.clock, sleep=self.clock.sleep,
                            windows=windows, opts={'cpus': 4}, **kw)

    def pack(self):
        p = self.dest / 'pc_assets' / ss.SEED
        return ss.read_pack(p) if p.is_file() else None


class HarvestTests(Base):
    def test_full_walk_makes_a_seed(self):
        ev = [(2, level(1, 'Cinema_1_1a.wdf'), 3), (6, level(2, 'Mission_01b.wdf'), 4), (20, level(3, 'Map.wdf', 'map', 0), 5),
              (30, '[SEED-HARVEST] all done: past the last map', 0)]
        r = self.seed([dict(events=ev, end_at=31)])
        self.assertTrue(r['ok'], r); self.assertEqual(r['why'], 'made'); self.assertEqual(r['shaders'], 12)
        self.assertEqual(len(self.pack()), 12)
        info = json.loads((self.dest / 'pc_assets' / ss.INFO).read_text())
        self.assertTrue(info['complete']); self.assertEqual(info['levels'], 3); self.assertEqual(info['budget'], 300)
        self.assertEqual(len(self.cmds), 1)
        c = self.cmds[0]
        self.assertEqual(c[1:4], ['--seed-harvest-mission', '0', '--seed-harvest-all'])
        self.assertIn('--harvest-budget', c); self.assertIn('--quick-test', c)
        for k in ('RECOMP_FB_HIDDEN', 'RECOMP_AUDIO_SILENT', 'RECOMP_SHADER_HARVEST_ONLY'): self.assertEqual(self.env[k], '1')
        self.assertEqual(self.env['RECOMP_SHADER_SEED'], '0')
        self.assertTrue(self.env['LOCALAPPDATA'].startswith(str(self.work)))

    def test_budget_is_a_hard_cut_and_keeps_what_was_built(self):
        ev = [(5 + 10 * i, level(i + 1, 'L%d.wdf' % i), 2) for i in range(100)]       # far more than fits
        r = self.seed([dict(events=ev, end_at=None)], budget=120)
        self.assertTrue(r['ok'], r); self.assertTrue(r['why'].startswith('made (part'), r['why'])
        self.assertLessEqual(r['seconds'], 120.0)
        self.assertGreater(r['shaders'], 0)
        self.assertTrue(self.cmds and len(self.cmds) == 1)
        self.assertFalse(json.loads((self.dest / 'pc_assets' / ss.INFO).read_text())['complete'])

    def test_the_games_own_budget_is_a_part_seed_not_a_restart(self):
        ev = [(2, level(1, 'A.wdf'), 3), (4, '[SEED-HARVEST] all done: the time budget is used up; 1 level(s)', 0)]
        r = self.seed([dict(events=ev, end_at=6)])
        self.assertTrue(r['ok'], r)
        self.assertEqual(len(self.cmds), 1)
        self.assertEqual(r['why'], 'made (part: time)')
        self.assertFalse(json.loads((self.dest / 'pc_assets' / ss.INFO).read_text())['complete'])

    def test_crash_restarts_once_after_the_failed_level(self):
        a = [(2, level(1, 'A.wdf', idx=0), 2), (6, level(2, 'B.wdf', idx=1), 2), (8, '[CRASH] access violation', 0)]
        b = [(2, level(1, 'C.wdf', idx=2), 2), (5, '[SEED-HARVEST] all done: past the last map', 0)]
        r = self.seed([dict(events=a, end_at=None), dict(events=b, end_at=6)])
        self.assertTrue(r['ok'], r)
        self.assertEqual(len(self.cmds), 2)
        self.assertEqual(self.cmds[1][1:4], ['--seed-harvest-mission', '2', '--seed-harvest-all'])
        self.assertEqual(r['shaders'], 6)

    def test_crash_on_a_map_restarts_on_the_next_map(self):
        a = [(2, level(1, 'M.wdf', 'map', 3), 1), (4, 'xbox_HeapAlloc: out of memory (requested 1)', 0)]
        b = [(2, level(1, 'N.wdf', 'map', 4), 1), (4, '[SEED-HARVEST] all done', 0)]
        self.seed([dict(events=a), dict(events=b, end_at=5)])
        self.assertEqual(self.cmds[1][1:3], ['--seed-harvest', '4'])
        self.assertNotIn('--seed-harvest-all', self.cmds[1])

    def test_only_one_restart(self):
        crash = lambda i: [(2, level(1, 'X%d.wdf' % i, idx=i), 1), (3, '[CRASH] x', 0)]
        r = self.seed([dict(events=crash(0)), dict(events=crash(1)), dict(events=crash(2))])
        self.assertEqual(len(self.cmds), 2)
        self.assertTrue(r['ok']); self.assertEqual(r['shaders'], 2)

    def test_a_shown_window_means_no_seed(self):
        ev = [(2, level(1, 'A.wdf'), 3)]
        r = self.seed([dict(events=ev)], windows=lambda pid: ['MA2Window'] if pid == 4242 else [])
        self.assertFalse(r['ok']); self.assertIn('window', r['why']); self.assertIsNone(self.pack())

    def test_no_level_means_no_seed(self):
        r = self.seed([dict(events=[(1, '[PC-UI] boot', 0)], end_at=2, code=1)])
        self.assertFalse(r['ok']); self.assertIn('did not reach a level', r['why']); self.assertIsNone(self.pack())

    def test_boot_that_never_reaches_a_level_times_out(self):
        r = self.seed([dict(events=[], end_at=None)])
        self.assertFalse(r['ok']); self.assertLess(r['seconds'], 300)

    def test_stall_ends_the_launch(self):
        ev = [(2, level(1, 'A.wdf', idx=0), 2)]
        r = self.seed([dict(events=ev, end_at=None), dict(events=[(1, level(1, 'B.wdf', idx=1), 1), (2, '[SEED-HARVEST] all done', 0)], end_at=3)])
        self.assertTrue(r['ok']); self.assertEqual(r['shaders'], 3)
        self.assertTrue(any('stalled' in l for l in self.logs), self.logs)

    def test_compiler_errors_never_raise_and_leave_no_seed(self):
        ev = [(2, level(1, 'A.wdf'), 3), (4, '[SEED-HARVEST] all done', 0)]
        r = self.seed([dict(events=ev, end_at=5)], compiler=FakeCompiler(boom=True))
        self.assertFalse(r['ok']); self.assertIsNone(self.pack())
        r = self.seed([dict(events=ev, end_at=5)], compiler=FakeCompiler(fail=True))
        self.assertFalse(r['ok']); self.assertIsNone(self.pack())

    def test_a_launch_that_raises_never_raises(self):
        def launch(*a): raise OSError('no exe')
        r = ss.make_seed(self.dest, self.work, self.kernel, log=self.logs.append, launch=launch, compiler=FakeCompiler(),
                         clock=self.clock, sleep=self.clock.sleep, windows=lambda pid: [])
        self.assertFalse(r['ok']); self.assertIn('OSError', r['why']); self.assertIsNone(self.pack())

    def test_switch_off(self):
        os.environ['MA2_SHADER_SEED'] = '0'
        try: r = self.seed([])
        finally: os.environ.pop('MA2_SHADER_SEED', None)
        self.assertFalse(r['ok']); self.assertIn('switched off', r['why'])

    def test_kept_seed_on_update_and_stale_seed_rebuilt(self):
        ev = [(2, level(1, 'A.wdf'), 3), (4, '[SEED-HARVEST] all done', 0)]
        self.assertTrue(self.seed([dict(events=ev, end_at=5)])['ok'])
        keep = Path(self.tmp.name) / 'keep'; keep.mkdir()
        for f in (ss.SEED, ss.LEVELS, ss.INFO): (keep / f).write_bytes((self.dest / 'pc_assets' / f).read_bytes())
        self.cmds.clear()
        r = self.seed([], keep=keep)
        self.assertTrue(r['reused']); self.assertEqual(r['shaders'], 3); self.assertEqual(self.cmds, [])
        (self.kernel / ss.TRANSLATOR_FILES[0]).write_text('changed')          # a translator change: stale
        r = self.seed([dict(events=ev, end_at=5)], keep=keep)
        self.assertFalse(r['reused']); self.assertTrue(r['ok']); self.assertEqual(len(self.cmds), 1)

    def test_unreadable_source_is_left_out(self):
        bad = Path(self.work / 'src'); bad.mkdir(parents=True)
        (bad / ('v2-%016X-10-o3.psc.src' % 1)).write_bytes(ss.SRC_MAGIC + b'main ps_5_0\nwrong')
        ev = [(2, level(1, 'A.wdf'), 2), (4, '[SEED-HARVEST] all done', 0)]
        r = self.seed([dict(events=ev, end_at=5)])
        self.assertTrue(r['ok']); self.assertEqual(r['shaders'], 2)


class BuilderTests(unittest.TestCase):
    def test_tail_estimate_and_limit(self):
        with tempfile.TemporaryDirectory() as d:
            for i in range(20): write_src(Path(d) / 'src', i)
            b = ss.Builder(Path(d) / 'src', Path(d) / 'cache', FakeCompiler(), 3, 1)
            self.assertGreaterEqual(b.tail(3), 0.0)
            b.scan()
            self.assertEqual(b.found, 20)
            out = b.close(time.monotonic() + 10)
            self.assertEqual(len(out), 20); self.assertEqual(b.backlog(), 0)


if __name__ == '__main__':
    unittest.main(verbosity=1)
