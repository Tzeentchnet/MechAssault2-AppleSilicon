"""1.2.2 shader seed (BRIEF-seed.md): the install-time harvest and its safety rails.
  - Level exits: the harvest ends levels directly (level descriptor +0x10C / +0x118). A direct exit written while a
    cutscene level plays crashed the unload (run_hop2). Players must never reach that: the only new write is in
    harvest_frame, which returns at once unless the harvest is on (set only by --seed-harvest / --seed-harvest-mission),
    and which never writes while a cutscene level is up. Every other +0x10C write in the game source is one of the
    1.2.1 custom-scenario exits, listed here by function name.
  - The forced tour (bots core) never runs in a cutscene level.
  - The install step (install.py "shaders", after the game and pc_assets are in place): --shader-seed / --no-shader-seed (on by
    default; RecompLauncher only with its tick), never fails the install (make_seed raising, failing or missing), the game is
    final before it runs, Cancel stops it, an update passes the previous seed as keep, off removes old seed files, the manifest
    lists the files, progress and launcher lines, the recomplauncher.json tick and the window's toggle (same label and note).
    make_seed is always a fake here: nothing is launched; the window is transparent and off screen (rig.py).
Run with Python 3.13:  python -B test_seed_122.py
"""
import re, sys, unittest
from pathlib import Path

WORK = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)

GAME = WORK / 'kit' / 'source' / 'game' / 'src'
SCN = GAME / 'scenario' / 'ma2_scenario.c'
BOTS = GAME / 'bots' / 'ma2_bots_core.c'

# Functions that wrote the level result before 1.2.2 (custom scenarios: the result screen, the editor's phantom level).
OLD_EXITS = {'end_decide', 'live_leave_phantom'}
FUNC = re.compile(r'^(?:static\s+)?(?:inline\s+)?[A-Za-z_][\w \*]*?\b(\w+)\s*\([^;{]*\)\s*\{?\s*$')


def functions(text):
    """(name, body) of each top-level function: a header line at column 0, braces counted from there."""
    lines = text.split('\n'); out = []; i = 0
    while i < len(lines):
        m = FUNC.match(lines[i]) if lines[i][:1] not in ('', ' ', '\t', '#', '/', '*', '}') else None
        if not m:
            i += 1; continue
        depth = 0; seen = False; body = []
        j = i
        while j < len(lines):
            s = re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//.*', '', lines[j])
            depth += s.count('{') - s.count('}'); seen = seen or '{' in s
            body.append(lines[j]); j += 1
            if seen and depth <= 0: break
            if not seen and j - i > 3: break
        if seen: out.append((m.group(1), '\n'.join(body)))
        i = j if seen else i + 1
    return out


RESULT_WRITE = re.compile(r'MEM32\(\s*[^)]*\+\s*0x10C\s*\)\s*=(?!=)\s*(?!0\s*;)')


class LevelExits(unittest.TestCase):
    def test_every_result_write_is_known(self):
        sites = {}
        for path in GAME.rglob('*.c'):
            if 'recomp' in path.parts and 'gen' in path.parts: continue
            for name, body in functions(path.read_text(encoding='utf-8', errors='replace')):
                if RESULT_WRITE.search(body): sites.setdefault(name, path.name)
        self.assertIn('harvest_frame', sites)
        extra = set(sites) - OLD_EXITS - {'harvest_frame'}
        self.assertFalse(extra, 'new level-result writes outside the harvest: %s' % sorted(extra))

    def test_harvest_exit_needs_the_harvest_and_no_cutscene(self):
        body = dict(functions(SCN.read_text(encoding='utf-8')))['harvest_frame']
        lines = [l.strip() for l in body.split('\n')]
        first = next(l for l in lines[1:] if l and l != '{')
        self.assertEqual(first, 'if (!g_harvest.on) return 0;')
        writes = [i for i, l in enumerate(lines) if RESULT_WRITE.search(l)]
        self.assertTrue(writes)
        gate = next(i for i, l in enumerate(lines) if l.startswith('if (vtable == INGAME_VT && g_harvest.hop >= 0'))
        self.assertIn('!pc_display_cinematic_active()', lines[gate])
        depth = 0
        for i in range(gate, max(writes) + 1):   # every write sits inside the gated block
            depth += lines[i].count('{') - lines[i].count('}')
            if i in writes: self.assertGreater(depth, 0, 'line %d is outside the cutscene gate' % i)

    def test_harvest_is_only_switched_on_by_its_arguments(self):
        text = SCN.read_text(encoding='utf-8')
        funcs = functions(text)
        for name, body in funcs:
            for m in re.finditer(r'g_harvest\.on\s*=(?!=)\s*([^;]+);', body):
                if name == 'harvest_args':
                    self.assertRegex(m.group(1), r'g_harvest\.(map|mission) >= 0')
                else:
                    self.assertEqual(m.group(1).strip(), '0', '%s switches the harvest on' % name)
        args = dict(funcs)['harvest_args']
        for line in args.split('\n'):
            if 'g_harvest.on =' in line and '= 0;' not in line:
                self.assertRegex(line, r'L"--seed-harvest(-mission)?"')

    def test_tour_stays_out_of_cutscenes(self):
        text = BOTS.read_text(encoding='utf-8')
        self.assertRegex(text, r'const int on = [^;]*!pc_display_cinematic_active\(\)')


# ---------------------------------------------------------------------------- the install step (install.py, gui.py, recomplauncher.json)
# Everything below uses fakes: make_seed is replaced by a fake module, the game is never started, the window is transparent and off
# screen (rig.py), and the CLI is only parsed (the Installer is a recorder).
import json, os, shutil, tempfile, types                                     # noqa: E402
from unittest import mock                                                    # noqa: E402
import rig                                                                   # noqa: E402  (the window: transparent, off screen, never activated)
from rig import pump                                                         # noqa: E402
import install, precheck, progress, selfupdate                               # noqa: E402
gui = rig.gui
TMP = WORK / 'tests' / 'tmp'
LINE = 'Building shaders ahead of time: 212 found, 180 built, 3:10 left'


def seed_files(folder, tag=b'old'):
    folder.mkdir(parents=True, exist_ok=True)
    for n in install.SEED_FILES: (folder / n).write_bytes(tag + b' ' + n.encode())


def fake_seed_module(fn):
    """A stand-in for shader_seed with make_seed = fn (same signature as the real one)."""
    m = types.ModuleType('shader_seed'); m.make_seed = fn
    return mock.patch.dict(sys.modules, {'shader_seed': m})


class Base(unittest.TestCase):
    def setUp(self):
        TMP.mkdir(parents=True, exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix='ma2-seed122-', dir=str(TMP)))
        self.d = self.tmp / 'Game'
        for rel in ('MechAssault 2.exe', 'game_files/ma2.xbe', 'pc_assets/common.mgf'):
            (self.d / rel).parent.mkdir(parents=True, exist_ok=True); (self.d / rel).write_bytes(b'x')
        self.logs = []

    def tearDown(self):
        mock.patch.stopall()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def inst(self, **kw):
        i = install.Installer(None, self.d, log=self.logs.append, keep_awake=False, **kw)
        i.state = {'done': []}; i.work.mkdir(parents=True, exist_ok=True)
        return i

    def args(self, *argv):
        """install.main()'s own parser on argv (parsed only)."""
        import argparse
        real, got = argparse.ArgumentParser.parse_args, {}
        def grab(p, *a, **k):
            got['a'] = real(p, *a, **k); raise SystemExit('parsed')
        with mock.patch.object(sys, 'argv', ['install.py'] + list(argv)), mock.patch.object(argparse.ArgumentParser, 'parse_args', grab):
            with self.assertRaises(SystemExit): install.main()
        return got['a']


class Flags(Base):
    def test_on_by_default_off_with_the_flag(self):
        d = str(self.d)
        self.assertTrue(install.shader_choice(self.args('--dest', d)))
        self.assertTrue(install.shader_choice(self.args('--dest', d, '--shader-seed')))
        self.assertFalse(install.shader_choice(self.args('--dest', d, '--no-shader-seed')))
        self.assertFalse(install.shader_choice(self.args('--dest', d, '--shader-seed', '--no-shader-seed')))

    def test_launcher_only_with_its_tick(self):
        """A tick only adds args: --recomplauncher builds the seed only when --shader-seed is given (an older recomplauncher.json
        without the tick sets up as 1.2.1 did)."""
        d = str(self.d)
        self.assertFalse(install.shader_choice(self.args('--recomplauncher', '--dest', d)))
        self.assertTrue(install.shader_choice(self.args('--recomplauncher', '--dest', d, '--shader-seed')))
        self.assertFalse(install.shader_choice(self.args('--recomplauncher', '--dest', d, '--shader-seed', '--no-shader-seed')))

    def recorder(self):
        made = []
        class Engine:
            def __init__(eng, *a, **kw):
                made.append(kw); eng.notes = []; eng.session_log = 'x.log'; eng.dest = self.d; eng.until = None
                eng.on_plan = eng.on_reuse = lambda *x: None
            def run(eng): pass
        return Engine, made

    def test_cli_passes_the_choice_to_the_engine(self):
        Engine, made = self.recorder()
        for extra, want in (((), True), (('--no-shader-seed',), False)):
            argv = ['install.py', '--xiso', str(self.tmp / 'x.iso'), '--dest', str(self.d)] + list(extra)
            with mock.patch.object(sys, 'argv', argv), mock.patch.object(install, 'Installer', Engine), \
                 mock.patch.object(selfupdate, 'cleanup_old', lambda *a, **k: 0), mock.patch('builtins.print', lambda *a, **k: None):
                install.main()
            self.assertIs(made[-1]['shaders'], want, extra)

    def test_launcher_passes_the_choice_to_the_engine_and_the_window(self):
        Engine, made = self.recorder()
        mock.patch.object(selfupdate, '_switched_off', False).start()
        mock.patch('builtins.print', lambda *a, **k: None).start()
        dest = self.tmp / 'library' / 'MechAssault 2 Expanded'
        for extra, want in (((), False), (('--shader-seed',), True)):
            a = self.args('--recomplauncher', '--xiso=' + str(self.tmp / 'x.iso'), '--dest', str(dest), *extra)
            with mock.patch.object(install, 'Installer', Engine):
                self.assertEqual(install.run_launcher(a, []), 0)
            self.assertIs(made[-1]['shaders'], want, extra)
        seen = []
        def window(dest, xiso, tex, videos, report=None, waiting=None, **kw):
            seen.append(kw); return {'last': None, 'ran': False}
        for extra, want in (((), {}), (('--shader-seed',), {'shaders': True})):
            a = self.args('--recomplauncher', '--window', '--dest', str(dest), *extra)
            with mock.patch.object(gui, 'launcher_window', window), \
                 mock.patch.object(install, 'Installer', side_effect=AssertionError('the hidden step ran')):
                install.run_launcher(a, [])
            self.assertEqual(seen[-1], want)                                   # unticked: the 1.2.0 call, word for word


class Steps(Base):
    def test_the_step_sits_after_the_game_and_before_the_extras(self):
        names = self.inst().step_names()
        self.assertNotIn('shaders', names)                                     # off: the 1.2.1 steps
        names = install.Installer(None, self.d, ['2x'], True, shaders=True).step_names()
        self.assertEqual(names[names.index('install') + 1:], ['shaders', 'textures-2x', 'videos', 'finish'])
        i = self.inst(shaders=True); i.state = {'done': [], 'addons_only': True}       # the game is in place: still offered
        self.assertEqual(i.step_names(), ['check', 'shaders', 'finish'])
        self.assertEqual(dict((n, t) for n, t, _ in i.steps())['shaders'], 'Building shaders ahead of time')

    def run_step(self, fn, **kw):
        i = self.inst(shaders=True, **kw)
        status = []; i.on_status = status.append
        with fake_seed_module(fn): i.shader_seed()
        return i, status

    def test_a_raising_or_failing_make_seed_never_fails_the_install(self):
        def boom(*a, **k): raise RuntimeError('simulated')
        for fn, why in ((boom, 'RuntimeError: simulated'),
                        (lambda *a, **k: {'ok': False, 'shaders': 0, 'reused': False, 'why': 'the game did not reach a match (timeout)'},
                         'the game did not reach a match (timeout)'),
                        (lambda *a, **k: None, 'no result')):
            self.logs.clear()
            i, _ = self.run_step(fn)
            self.assertEqual(i.notes, [install.SEED_NOTE])
            self.assertIn('  ' + install.SEED_FAILED % why, self.logs)
            self.assertTrue(i.seed_changed)
            self.assertFalse((i.work / 'shader-seed').exists())               # the step's scratch folder goes
            self.assertTrue(any(e.split(' ', 1)[1].startswith('shaders: not built') for e in i.state.get('events', [])))   # Collect diagnostics

    def test_the_module_failing_to_import_never_fails_the_install(self):
        i = self.inst(shaders=True)
        with mock.patch.dict(sys.modules, {'shader_seed': None}):              # import shader_seed raises ImportError
            i.shader_seed()
        self.assertEqual(i.notes, [install.SEED_NOTE])

    def test_a_good_seed_status_and_arguments(self):
        got = {}
        def make_seed(dest, work, kernel_dir, log=print, status=lambda t: None, cancelled=lambda: False, opts=None, keep=None,
                      launch=None, compiler=None, budget=300):
            got.update(dest=Path(dest), work=Path(work), kernel=Path(kernel_dir), keep=keep, budget=budget, cancelled=cancelled(),
                       empty=Path(work).is_dir() and not any(Path(work).iterdir()))
            status(LINE); status('Building shaders ahead of time: 212 found, 181 built, 3:09 left')
            seed_files(Path(dest) / 'pc_assets', b'new')
            return {'ok': True, 'shaders': 212, 'reused': False, 'why': 'made', 'seconds': 1.0}
        i, status = self.run_step(make_seed)
        self.assertEqual(got['dest'], self.d); self.assertTrue(got['empty'])
        self.assertEqual(got['work'].parent, i.work)                             # the installer's own work area
        self.assertEqual(got['kernel'], install.KIT / 'source' / 'runtime' / 'src' / 'kernel')
        self.assertIsNone(got['keep']); self.assertEqual(got['budget'], install.SEED_BUDGET); self.assertFalse(got['cancelled'])
        self.assertEqual(status[:2], [LINE, 'Building shaders ahead of time: 212 found, 181 built, 3:09 left'])   # the progress line
        self.assertIn('  ' + LINE, self.logs)                                    # logged at most every 10 s: the first one only
        self.assertNotIn('  Building shaders ahead of time: 212 found, 181 built, 3:09 left', self.logs)
        self.assertEqual(i.notes, []); self.assertFalse(got['work'].exists())

    def test_an_older_make_seed_without_budget_still_runs(self):
        def make_seed(dest, work, kernel_dir, log=print, status=lambda t: None, cancelled=lambda: False, opts=None, keep=None,
                      launch=None, compiler=None):
            return {'ok': True, 'shaders': 3, 'reused': False, 'why': 'made'}
        i, _ = self.run_step(make_seed)
        self.assertEqual(i.notes, [])

    def test_cancel_stops_and_keeps_the_kept_seed_for_resume(self):
        seed_files(self.d / 'pc_assets')
        def make_seed(dest, work, kernel_dir, cancelled=lambda: False, **k):
            i.cancelled = True; self.assertTrue(cancelled()); return {'ok': False, 'why': 'cancelled'}
        i = self.inst(shaders=True)
        with fake_seed_module(make_seed), self.assertRaises(install.Stop) as cm: i.shader_seed()
        self.assertEqual(cm.exception.kind, 'cancelled')
        self.assertTrue((i.work / 'shader-seed-keep' / 'shader-seed.pack').is_file())

    def test_a_failing_step_inside_run_steps_finishes_the_install(self):
        """The real run_steps: the game is made final first (a stop here can never put the old game back), then the step fails
        quietly and the install carries on to finish."""
        order = []
        i = self.inst(shaders=True)
        i.state = {'done': ['check', 'disc', 'extract', 'analyze', 'recompile', 'generate', 'patch', 'build', 'assets', 'install']}
        i.check = lambda: order.append('check')
        i.finalize_core = lambda: (order.append('final'), i.state.__setitem__('core_done', True))
        i.finish = lambda: order.append('finish')
        def boom(*a, **k): order.append('seed'); raise RuntimeError('simulated')
        with fake_seed_module(boom): i.run_steps()
        self.assertEqual(order, ['check', 'final', 'seed', 'finish'])
        self.assertIn('shaders', i.state['done']); self.assertEqual(i.notes, [install.SEED_NOTE])


class UpdateAndManifest(Base):
    def test_update_passes_the_previous_seed_as_keep(self):
        seed_files(self.d / 'pc_assets')
        old = {n: (self.d / 'pc_assets' / n).read_bytes() for n in install.SEED_FILES}
        i = self.inst(shaders=True, update=True); i.state = {'done': [], 'update': True}
        fake_assets = types.ModuleType('pc_assets')
        def build(dest, log=print):
            (Path(dest) / 'pc_assets').mkdir(); (Path(dest) / 'pc_assets' / 'common.mgf').write_bytes(b'new menus')
        fake_assets.build = build
        with mock.patch.dict(sys.modules, {'pc_assets': fake_assets}): i.assets()
        self.assertFalse((self.d / 'pc_assets' / 'shader-seed.pack').exists())   # pc_assets was replaced ...
        got = {}
        def make_seed(dest, work, kernel_dir, keep=None, **k):                   # ... and the step gets the old seed to check
            got['keep'] = {n: (Path(keep) / n).read_bytes() for n in install.SEED_FILES}
            for n in install.SEED_FILES: shutil.copy2(Path(keep) / n, Path(dest) / 'pc_assets' / n)
            return {'ok': True, 'shaders': 9, 'reused': True, 'why': 'kept from the previous install'}
        with fake_seed_module(make_seed): i.shader_seed()
        self.assertEqual(got['keep'], old)
        self.assertEqual({n: (self.d / 'pc_assets' / n).read_bytes() for n in install.SEED_FILES}, old)
        self.assertFalse((i.work / 'shader-seed-keep').exists())
        self.assertTrue(any('kept from the previous install' in l for l in self.logs), self.logs)

    def test_addon_run_passes_the_installed_seed_as_keep(self):
        seed_files(self.d / 'pc_assets')
        got = {}
        def make_seed(dest, work, kernel_dir, keep=None, **k):
            got['keep'] = keep and sorted(p.name for p in Path(keep).iterdir()); return {'ok': True, 'shaders': 1, 'reused': True}
        i = self.inst(shaders=True)
        with fake_seed_module(make_seed): i.shader_seed()
        self.assertEqual(got['keep'], sorted(install.SEED_FILES))

    def test_option_off_removes_the_old_seed(self):
        seed_files(self.d / 'pc_assets'); (self.d / 'pc_assets' / 'shader-seed.pack.tmp').write_bytes(b't')
        mock.patch.object(install, 'clear_resume_after_restart', lambda: False).start()
        i = self.inst(update=True); i.state = {'done': [], 'update': True}; i.settle = lambda core=False: None; i.keep_work = True
        i.finish()
        self.assertEqual(sorted(p.name for p in (self.d / 'pc_assets').iterdir()), ['common.mgf'])
        self.assertTrue(i.seed_changed)
        seed_files(self.d / 'pc_assets')
        i = self.inst(shaders=True); i.settle = lambda core=False: None; i.keep_work = True
        i.finish()                                                              # on: finish leaves the seed alone
        self.assertTrue(all((self.d / 'pc_assets' / n).is_file() for n in install.SEED_FILES))

    def test_the_manifest_lists_the_seed_files(self):
        seed_files(self.d / 'pc_assets')
        files = install.manifest_files(self.d)
        for n in install.SEED_FILES: self.assertIn('pc_assets/' + n, files)

    def test_an_addon_run_writes_the_manifest_again_when_the_seed_changed(self):
        install.write_manifest(self.d)                                          # the install's manifest, before the seed
        seed_files(self.d / 'pc_assets', b'new')
        i = self.inst(shaders=True); i.state = {'done': ['check']}
        i.write_stamp = lambda ini: None; i.record_cache = lambda: None; i.commit_previous = lambda: None
        i.settle()
        self.assertNotIn('pc_assets/shader-seed.pack', install.read_manifest(self.d)['files'])   # nothing changed: as before
        i.seed_changed = True; i.settle()
        m = install.read_manifest(self.d)['files']
        for n in install.SEED_FILES: self.assertIn('pc_assets/' + n, m)
        self.assertEqual(m['pc_assets/shader-seed.pack'][1], install.sha256(self.d / 'pc_assets' / 'shader-seed.pack'))


class Progress(unittest.TestCase):
    def test_progress_and_launcher_lines(self):
        t = [0.0]
        m = progress.ProgressModel(['check', 'install', 'shaders', 'finish'], clock=lambda: t[0])
        m.step('check'); m.step('install'); m.step('shaders'); t[0] = 50.0
        m.feed('  ' + LINE)
        self.assertEqual(m.stage_detail('shaders'), '212 found, 180 built, 3:10 left')
        self.assertAlmostEqual(m.sub['shaders'], 50 / 240.0, places=3)
        self.assertEqual(install.launcher_text('shaders', 'Building shaders ahead of time', m.stage_detail('shaders')), LINE)
        self.assertEqual(install.launcher_text('shaders', 'Building shaders ahead of time', ''), 'Building shaders ahead of time')
        out = []
        rep = install.LauncherProgress(out.append, clock=lambda: t[0])
        rep.plan(['check', 'install', 'shaders', 'finish']); rep.step(3, 4, 'Building shaders ahead of time', 'shaders', False)
        rep.log('  ' + LINE)
        self.assertRegex(out[-1], r'^progress 0\.\d\d ' + re.escape(LINE) + '$')
        self.assertIn(('shaders', 'Building shaders ahead of time', ('shaders',)), gui.PHASES)


class Launcher(unittest.TestCase):
    def setUp(self):
        self.m = json.loads((WORK / 'recomplauncher.json').read_text(encoding='utf-8'))
        self.opts = self.m['prepare']['options']

    def test_the_tick(self):
        o = next(x for x in self.opts if x['id'] == 'shader_seed')
        self.assertEqual(set(o), {'id', 'label', 'note', 'os', 'default', 'args'})
        self.assertEqual((o['default'], o['args'], o['os']), (True, ['--shader-seed'], ['windows', 'linux']))
        self.assertEqual(o['label'], gui.SEED_LABEL)
        self.assertEqual(o['note'], gui.SEED_TEXT + ' ' + gui.SEED_COST)
        self.assertEqual(self.opts[-1]['id'], 'installer_window')                # the window tick stays last
        src = (WORK / 'kit' / 'installer' / 'install.py').read_text(encoding='utf-8')
        self.assertIn("add_argument('--shader-seed'", src)
        self.assertNotRegex(o['note'].lower(), r'reddit|discord|github|report your|post ')
        self.assertIn('35 minutes', self.m['prepare']['label'])                  # the step adds up to 5 minutes
        self.assertNotIn('version', self.m['prepare'])                           # the build output did not change


class Window(unittest.TestCase):
    def tearDown(self):
        for r in getattr(self, 'roots', []):
            try: r.destroy()
            except Exception: pass

    def visible_texts(self, app):
        cv = app.cv
        return [cv.itemcget(i, 'text') for i in cv.find_withtag('s') if cv.type(i) == 'text']

    def into_footer(self, app):
        cv, dp = app.cv, app.k.dp
        ft, tol = dp(app.H) - dp(64), dp(2) + 2
        bad = []
        for i in cv.find_withtag('s'):
            b = cv.bbox(i)
            if not b or cv.type(i) not in ('text', 'window'): continue
            if b[1] < ft - tol and b[3] > ft + tol: bad.append((cv.type(i), b, cv.itemcget(i, 'text') if cv.type(i) == 'text' else ''))
        return bad

    def test_install_options_has_the_toggle_on_by_default(self):
        root, app = rig.make(); self.roots = [root]
        app.facts['reco'] = {'rec': '2x', 'can': True, 'videos': True, 'engine': 'pytorch', 'reason': 'x'}
        app.go('options'); pump(root, 0.3)
        self.assertIn('o_seed', app.w); self.assertIs(app.w['o_seed'].value, True)
        self.assertIn(gui.SEED_LABEL, self.visible_texts(app))
        self.assertIn(gui.SEED_COST, self.visible_texts(app))
        self.assertEqual(' '.join(t for t in self.visible_texts(app) if t and t in gui.SEED_TEXT), gui.SEED_TEXT)
        self.assertTrue(app.params()['shaders'])
        app.w['o_seed'].invoke(); pump(root, 0.1)
        self.assertFalse(app.seed); self.assertFalse(app.params()['shaders'])
        self.assertEqual(self.into_footer(app), [])
        app.texture = '4x'; app.render(); pump(root, 0.2)
        self.assertEqual(self.into_footer(app), [])
        app.mode = 'update'; app.go('options'); pump(root, 0.3)                  # every section (Rebuild too): still above the footer
        self.assertIn('o_clean', app.w); self.assertIn('o_seed', app.w)
        self.assertEqual(self.into_footer(app), [])

    def test_the_launcher_tick_decides_in_the_window(self):
        import tkinter as tk, ui_theme
        ui_theme.load_fonts()
        for kw, want in (({}, False), ({'shaders': True}, True)):
            root = tk.Tk(); rig.KEEP.append(root); self.roots = getattr(self, 'roots', []) + [root]
            root.withdraw(); root.attributes('-alpha', 0.0); root.attributes('-toolwindow', True)
            tmp = Path(tempfile.mkdtemp(prefix='ma2-seed122w-', dir=str(TMP)))
            self.addCleanup(shutil.rmtree, tmp, True)
            app = gui.App(root, scale=1.0, launcher=dict(dest=str(tmp / 'MechAssault 2'), xiso=None, textures=[], videos=False,
                                                         report=None, waiting=install.LAUNCHER_WAITING, **kw))
            app.launch = lambda what, path: None
            pump(root, 0.2)
            self.assertIs(app.seed, want); self.assertIs(app.params()['shaders'], want)


if __name__ == '__main__':
    unittest.main()
