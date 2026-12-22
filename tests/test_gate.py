"""Unit tests of tools/gate.py: the skip cache and the identity/trailer check on a commit range, on a temp git repo.

    py -3.13 -m unittest discover -s tests -p test_gate.py
"""
import os, shutil, subprocess, sys, tempfile, unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import gate  # noqa: E402

GOOD = ('Mazillion', '356046491+Mazillion@users.noreply.github.com')
OTHER = ('Other', '1+other@users.noreply.github.com')


class Repo:
    def __init__(self, root):
        self.root = Path(root)
        self.hooks = self.root.parent / 'nohooks'
        self.hooks.mkdir(exist_ok=True)
        self.git('init', '-q', '-b', 'main')

    def git(self, *args, who=GOOD, committer=None):
        c = committer or who
        env = dict(os.environ, GIT_AUTHOR_NAME=who[0], GIT_AUTHOR_EMAIL=who[1], GIT_COMMITTER_NAME=c[0],
                   GIT_COMMITTER_EMAIL=c[1])
        r = subprocess.run(['git', '-c', 'core.hooksPath=' + str(self.hooks), '-c', 'commit.gpgsign=false', *args],
                           cwd=str(self.root), env=env, capture_output=True, text=True, creationflags=gate.HIDDEN)
        if r.returncode:
            raise AssertionError(r.stderr)
        return r.stdout.strip()

    def commit(self, name, text, msg='change', **kw):
        p = self.root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding='utf-8')
        self.git('add', name)
        self.git('commit', '-q', '-m', msg, **kw)
        return self.git('rev-parse', 'HEAD')


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='ma2-gate-test-'))
        (self.tmp / 'repo').mkdir()
        self.repo = Repo(self.tmp / 'repo')
        self.base = self.repo.commit('a/one.txt', '1', 'start')
        self.repo.git('branch', 'base')

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)


class IdentityRange(Base):
    def test_clean_range(self):
        self.repo.commit('a/two.txt', '2', 'second')
        self.assertEqual(gate.check_range(self.repo.root, 'base'), [])
        self.assertEqual(gate.count_range(self.repo.root, 'base'), 1)

    def test_wrong_author_and_committer(self):
        sha = self.repo.commit('a/two.txt', '2', 'by someone else', who=OTHER)
        probs = gate.check_range(self.repo.root, 'base')
        self.assertEqual(len(probs), 2)
        self.assertTrue(probs[0].startswith(sha[:10]) and 'author is Other' in probs[0])
        self.assertIn('committer is Other', probs[1])

    def test_committer_only(self):
        self.repo.commit('a/two.txt', '2', 'committed by someone else', committer=OTHER)
        probs = gate.check_range(self.repo.root, 'base')
        self.assertEqual(len(probs), 1); self.assertIn('committer', probs[0])

    def test_trailers(self):
        self.repo.commit('a/two.txt', '2', 'fix\n\nCo-authored-by: X <1+x@users.noreply.github.com>')
        self.repo.commit('a/three.txt', '3', 'more\n\nGenerated with some tool')
        probs = gate.check_range(self.repo.root, 'base')
        self.assertEqual(len(probs), 2)
        self.assertTrue(all('trailer' in p for p in probs))

    def test_commits_before_base_not_checked(self):
        self.repo.git('checkout', '-q', '-b', 'side', 'base')
        bad = self.repo.commit('b.txt', 'x', 'old bad commit', who=OTHER)
        self.repo.git('checkout', '-q', 'main')
        self.repo.git('merge', '-q', '--no-ff', '-m', 'merge', 'side')
        self.assertEqual(len(gate.check_range(self.repo.root, 'base')), 2)          # the side commit is in range
        self.assertEqual(gate.check_range(self.repo.root, bad), [])                  # base past it: only the merge

    def test_bad_base(self):
        self.assertTrue(gate.check_range(self.repo.root, 'no-such-ref')[0].startswith('git log'))



class DiffCheck(Base):
    """gate_diff_check: the CR of a CRLF line is not trailing whitespace in a file that is CRLF throughout (kept byte for byte by
    .gitattributes '* -text'); everything else git diff --check finds still fails."""
    def put(self, name, data, msg='change'):
        p = self.repo.root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        self.repo.git('add', name)
        self.repo.git('commit', '-q', '-m', msg)

    def setUp(self):
        super().setUp()
        self.put('.gitattributes', b'* -text\n', 'attributes')
        self.put('w.c', b'int a;\r\nint b;\r\n', 'a CRLF file')
        self.put('u.c', b'int a;\nint b;\n', 'an LF file')
        self.repo.git('branch', '-f', 'base')

    def check(self):
        return gate.gate_diff_check({'repo': self.repo.root, 'base': 'base'})

    def test_a_line_added_to_a_crlf_file_in_its_own_endings_passes(self):
        self.put('w.c', b'int a;\r\nint b;\r\nint c;\r\n')
        ok, text = self.check()
        self.assertTrue(ok, text)
        self.assertIn('1 CRLF line(s) in CRLF files not counted', text)

    def test_a_real_trailing_space_in_a_crlf_file_fails(self):
        self.put('w.c', b'int a;\r\nint b;\r\nint c; \r\n')
        ok, text = self.check()
        self.assertFalse(ok)
        self.assertIn('w.c:3: trailing whitespace', text)

    def test_a_crlf_line_in_an_lf_file_fails(self):
        self.put('u.c', b'int a;\nint b;\nint c;\r\n')
        ok, text = self.check()
        self.assertFalse(ok)
        self.assertIn('u.c:3', text)

    def test_a_new_crlf_file_fails(self):
        self.put('n.h', b'int n;\r\n')
        ok, text = self.check()
        self.assertFalse(ok)
        self.assertIn('n.h:1', text)

    def test_uncommitted_changes_follow_the_same_rule(self):
        (self.repo.root / 'w.c').write_bytes(b'int a;\r\nint b;\r\nint d;\r\n')
        ok, text = self.check()
        self.assertTrue(ok, text)
        (self.repo.root / 'w.c').write_bytes(b'int a;\r\nint b;\r\nint d;\t\r\n')
        ok, text = self.check()
        self.assertFalse(ok)
        self.assertIn('uncommitted changes:', text)


class Globs(unittest.TestCase):
    def test_glob(self):
        rx = gate.glob_rx
        self.assertTrue(rx('**').match('a/b/c.py'))
        self.assertTrue(rx('kit/**').match('kit/x.py') and rx('kit/**').match('kit/a/b.c'))
        self.assertFalse(rx('kit/**').match('kitchen/x'))
        self.assertTrue(rx('tests/**/test_*.py').match('tests/test_a.py'))
        self.assertTrue(rx('tests/**/test_*.py').match('tests/x/y/test_a.py'))
        self.assertFalse(rx('*.md').match('docs/a.md'))
        self.assertTrue(rx('VERSION').match('VERSION') and not rx('VERSION').match('VERSION2'))

    def test_excludes(self):
        state = {'a/x': '1', 'a/y': '2', 'b/z': '3'}
        self.assertEqual(gate.match_inputs(state, ['a/**', '!a/y']), [('a/x', '1')])


class SkipCache(Base):
    def setUp(self):
        super().setUp()
        self.out = self.tmp / 'out'
        self.out.mkdir()
        self.count = self.out / 'count.txt'
        self.g = {'name': 't', 'profiles': ['quick'], 'inputs': ['a/**'],
                  'cmd': ['{py}', '-c', 'open(r"%s", "a").write("x")' % self.count]}
        self.cache = {}

    def run_gate(self, force=False, g=None):
        ctx = {'repo': self.repo.root, 'out': self.out, 'base': 'base', 'base_sha': self.base, 'head_sha': 'h',
               'short': 'h', 'private': None, 'code_id': 'c1'}
        return gate.run_gate(g or self.g, ctx, gate.tree_state(self.repo.root), self.cache, force)

    def runs(self):
        return len(self.count.read_text()) if self.count.exists() else 0

    def test_second_run_is_cached(self):
        self.assertEqual(self.run_gate()['status'], 'pass')
        r = self.run_gate()
        self.assertEqual(r['status'], 'cached'); self.assertEqual(self.runs(), 1)

    def test_other_files_do_not_rerun(self):
        self.run_gate()
        self.repo.commit('docs/readme.md', 'text')                   # committed, outside the inputs
        (self.repo.root / 'loose.txt').write_text('untracked')       # untracked, outside the inputs
        self.assertEqual(self.run_gate()['status'], 'cached'); self.assertEqual(self.runs(), 1)

    def test_changed_input_reruns(self):
        self.run_gate()
        (self.repo.root / 'a' / 'one.txt').write_text('changed, not committed')
        self.assertEqual(self.run_gate()['status'], 'pass'); self.assertEqual(self.runs(), 2)
        self.assertEqual(self.run_gate()['status'], 'cached')
        (self.repo.root / 'a' / 'new.txt').write_text('untracked input')
        self.assertEqual(self.run_gate()['status'], 'pass'); self.assertEqual(self.runs(), 3)
        (self.repo.root / 'a' / 'new.txt').unlink()
        self.assertEqual(self.run_gate()['status'], 'pass'); self.assertEqual(self.runs(), 4)

    def test_force_reruns(self):
        self.run_gate()
        self.assertEqual(self.run_gate(force=True)['status'], 'pass'); self.assertEqual(self.runs(), 2)

    def test_changed_command_reruns(self):
        self.run_gate()
        g = dict(self.g, cmd=self.g['cmd'] + ['extra'])
        self.assertEqual(self.run_gate(g=g)['status'], 'pass'); self.assertEqual(self.runs(), 2)

    def test_failure_is_not_cached(self):
        g = dict(self.g, cmd=['{py}', '-c', 'open(r"%s", "a").write("x"); raise SystemExit(3)' % self.count])
        r = self.run_gate(g=g)
        self.assertEqual(r['status'], 'fail'); self.assertEqual(r['summary'], 'exit 3')
        self.assertEqual(self.run_gate(g=g)['status'], 'fail'); self.assertEqual(self.runs(), 2)
        self.assertNotIn('t', self.cache)

    def test_missing_artifact_reruns(self):
        art = self.out / 'artifact.bin'
        art.write_bytes(b'1')
        self.run_gate()
        self.cache['t']['artifacts'] = [str(art)]
        self.assertEqual(self.run_gate()['status'], 'cached')
        art.unlink()
        self.assertEqual(self.run_gate()['status'], 'pass'); self.assertEqual(self.runs(), 2)

    def test_requires_and_private(self):
        g = dict(self.g, requires=['tools/not_here.py'])
        r = self.run_gate(g=g)
        self.assertEqual(r['status'], 'skipped'); self.assertIn('not present', r['note'])
        g = dict(self.g, cmd=['{py}', '-c', 'pass', '{private}'])
        self.assertEqual(self.run_gate(g=g)['status'], 'skipped')
        self.assertEqual(self.runs(), 0)

    def test_probe(self):
        g = dict(self.g, probe=['{py}', '-c', 'print("not available: no tool"); raise SystemExit(3)'])
        r = self.run_gate(g=g)
        self.assertEqual(r['status'], 'skipped'); self.assertIn('no tool', r['note']); self.assertEqual(self.runs(), 0)
        g = dict(self.g, probe=['{py}', '-c', 'pass'])
        self.assertEqual(self.run_gate(g=g)['status'], 'pass'); self.assertEqual(self.runs(), 1)

    def test_result_files(self):
        res = {'profile': 'quick', 'short': 'abc', 'dirty': False, 'branch': 'b', 'base': 'v2', 'base_commit': '0' * 40,
               'started': 'now', 'wall_s': 1.0, 'result': 'fail',
               'gates': [{'name': 'x', 'status': 'fail', 'seconds': 1.0, 'note': '', 'summary': 'exit 1', 'tail': 'boom'}]}
        stem = gate.write_results(self.out, res)
        self.assertTrue(stem.with_suffix('.json').is_file())
        md = stem.with_suffix('.md').read_text(encoding='utf-8')
        self.assertIn('| x | fail | 1.0 | exit 1 |', md); self.assertIn('boom', md)


class Profiles(unittest.TestCase):
    def test_task_includes_quick(self):
        q = [g['name'] for g in gate.gates_for('quick')]
        t = [g['name'] for g in gate.gates_for('task')]
        self.assertEqual(t[:len(q)], q); self.assertIn('build', t); self.assertNotIn('build', q)

    def test_installer_name(self):
        repo = Path(__file__).resolve().parents[1]
        self.assertEqual(gate.dist_installer(repo).name, 'MechAssault 2 Expanded Installer.exe')
        self.assertEqual(gate.dist_installer(Path(tempfile.mkdtemp())).name, 'MechAssault 2 Recomp Installer.exe')

    def test_rc_stub(self):
        self.assertEqual(gate.main(['rc']), 2)

    def test_table_entries(self):
        for g in gate.GATES:
            self.assertTrue(('cmd' in g) != ('fn' in g), g['name'])
            self.assertIsInstance(g['inputs'], list)
            if 'fn' in g:
                self.assertTrue(callable(getattr(gate, g['fn'])))


class CompareTests(unittest.TestCase):
    """tools/compare.py (whole-game A/B) and tools/game_run.py (hidden launcher): log parsing, verdicts, game slots."""
    LOG = ('[XA2] submitted=10 queued=3 underruns=1 backpressure=0 engine-glitches=0 error=00000000 total=10 dropped=0 stalls=0 reopens=0\n'
           '[PERF] 143.90 fps; GPU draws 1.0 ms/frame (5 batches); vertex 0.1 ms/frame; parallel raster 0.0 ms/frame (0 jobs)\n'
           '[PERF-PACING] 700 frames; median 6.900 ms; p95 7.200 ms; p99 8.000 ms; max 20.000 ms; over 16.7 ms 1; over 33.3 ms 0\n'
           '[PERF-PACING] 300 frames; median 7.000 ms; p95 7.500 ms; p99 9.000 ms; max 40.000 ms; over 16.7 ms 2; over 33.3 ms 1\n'
           '[APU-TIME] 5.0 s: 7500 frames (100% of real time); VP 150 ms (10.0 voices/frame, max 20), GP 1500 ms, EP 100 ms; DSP on its own thread; resyncs=0\n'
           '[XA2] submitted=99 queued=3 underruns=3 backpressure=0 engine-glitches=0 error=00000000 total=99 dropped=0 stalls=1 reopens=0\n')

    @classmethod
    def setUpClass(cls):
        import compare, game_run
        cls.c, cls.g = compare, game_run

    def test_parse(self):
        m, xa = self.c.parse_window(self.LOG)
        self.assertEqual(m['frames'], 1000)
        self.assertAlmostEqual(m['median_ms'], 6.93)
        self.assertAlmostEqual(m['p99_ms'], 8.3)
        self.assertEqual((m['worst_ms'], m['over_33ms'], m['fps']), (40.0, 1, 143.9))
        self.assertEqual((m['gp_ms_per_s'], m['ep_ms_per_s']), (300.0, 20.0))
        self.assertEqual(self.c.xa_delta([], xa)['underruns'], 2)
        self.assertEqual(self.c.xa_delta(xa[:1], xa[1:])['stalls'], 1)

    def test_verdicts(self):
        A = [{'median_ms': 7.0, 'p99_ms': 9.0, 'underruns': 1}, {'median_ms': 7.1, 'p99_ms': 9.5, 'underruns': 0}]
        same = [{'median_ms': 7.05, 'p99_ms': 9.2, 'underruns': 0}, {'median_ms': 7.0, 'p99_ms': 9.1, 'underruns': 1}]
        self.assertEqual(self.c.verdict(A, same)[0], 'PASS')
        slow = [{'median_ms': 8.0, 'p99_ms': 12.0, 'underruns': 0}] * 2
        self.assertEqual(self.c.verdict(A, slow)[0], 'FAIL')
        fast = [{'median_ms': 6.0, 'p99_ms': 8.0, 'underruns': 0}] * 2
        self.assertEqual(self.c.verdict(A, fast)[0], 'BETTER')
        more = [{'median_ms': 7.0, 'p99_ms': 9.0, 'underruns': 5}] * 2
        self.assertEqual(self.c.verdict(A, more)[0], 'FAIL')
        crash = [dict(same[0], crash=True), same[1]]
        self.assertEqual(self.c.verdict(A, crash)[0], 'FAIL')
        wide = [{'median_ms': 7.0, 'p99_ms': 9.0}, {'median_ms': 7.0, 'p99_ms': 12.0}]
        self.assertEqual(self.c.verdict(wide, [{'median_ms': 7.0, 'p99_ms': 11.0}] * 2)[0], 'NOISY')
        bots_a = [dict(A[0], bots={'bot_speed': 5.0}), dict(A[1], bots={'bot_speed': 5.5})]
        self.assertEqual(self.c.verdict(bots_a, [dict(a, bots={'bot_speed': 5.2}) for a in A])[0], 'PASS')
        self.assertEqual(self.c.verdict(bots_a, [dict(a, bots={'bot_speed': 2.0}) for a in A])[0], 'FAIL')

    def test_slots(self):
        d = Path(tempfile.mkdtemp())
        try:
            a = self.g.take_slot(d, os.getpid(), wait=5)
            b = self.g.take_slot(d, os.getpid(), wait=5)
            self.assertNotEqual(a, b)
            with self.assertRaises(RuntimeError):      # both slots held by a live process: wait, never take
                self.g.take_slot(d, os.getpid(), wait=3)
            a.write_text('999999')                       # holder gone: the slot is reclaimed
            self.assertEqual(self.g.take_slot(d, os.getpid(), wait=10), a)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def test_keys(self):
        self.assertEqual([self.g.vk(k) for k in ('w', 'Enter', 'down', 'F5', '113')], [87, 13, 40, 116, 113])


class FeaturesTests(unittest.TestCase):
    """tools/features.py: lane switches default off; the switch-off regression is compare.py with no switches in B."""
    @classmethod
    def setUpClass(cls):
        import features
        cls.f = features

    def reg(self, **defaults):
        return {'switches': [{'name': k, 'default': v} for k, v in defaults.items()]}

    def test_static(self):
        feats = {'lanes': [{'name': 'x', 'switches': ['RECOMP_A', 'RECOMP_B', 'RECOMP_C']}]}
        ok, lines = self.f.static_check(feats, self.reg(RECOMP_A='0', RECOMP_B='unset'))
        self.assertTrue(ok); self.assertIn('not in the registry', lines[2])
        ok, lines = self.f.static_check(feats, self.reg(RECOMP_A='0', RECOMP_B='unknown', RECOMP_C='1'))
        self.assertFalse(ok); self.assertIn('WARNING', lines[1]); self.assertIn('FAIL', lines[2])

    def test_repo_lanes_pass(self):
        import json
        tools = Path(__file__).resolve().parents[1] / 'tools'
        ok, _ = self.f.static_check(self.f.load(), json.loads((tools / 'switches.json').read_text(encoding='utf-8')))
        self.assertTrue(ok)

    def test_compare_argv(self):
        feats = {'lanes': [{'name': 'shadows', 'switches': ['RECOMP_S'], 'on_env': {'RECOMP_S': '1'}}]}
        ns = lambda **k: type('A', (), dict(dict(shipped='A', merged='B', scenarios='bots2,menus', runs=2, bot_map='m',
                                                  on=None, locks=None, out=None, seconds=None, low=False), **k))
        argv = self.f.compare_argv(ns(), feats)
        self.assertIn('features-off', argv); self.assertNotIn('--b-env', argv)
        argv = self.f.compare_argv(ns(on='shadows', low=True), feats)
        self.assertEqual(argv[argv.index('--b-env') + 1], 'RECOMP_S=1'); self.assertIn('--low', argv)
        with self.assertRaises(SystemExit):
            self.f.compare_argv(ns(on='nope'), feats)
        import compare
        self.assertIn('2v2', compare.SCENARIOS['bots2']['args'])

    def test_gate_entry(self):
        self.assertEqual(gate.main(['features', '--static']), 0)


class Isolation(Base):
    """Concurrent gate runs sharing one --out (2026-12-04: shared work/ and logs/ gave LNK1104 in game-c, and one run
    reported another worktree's py-installer log as its own)."""

    def ctx(self, run):
        out = self.tmp / 'out'
        d = out / 'runs' / run
        return {'repo': self.repo.root, 'out': out, 'base': 'base', 'base_sha': self.base, 'head_sha': 'h', 'short': 'h',
                'private': None, 'code_id': 'c1', 'logs': d / 'logs', 'work': d / 'work'}

    def test_run_id(self):
        a = gate.run_id(Path('D:/ma2/work/lane one'), 'abcdef0123456789', 11)
        self.assertEqual(a, 'lane_one-abcdef0123-11')
        self.assertNotEqual(a, gate.run_id(Path('D:/ma2/work/lane two'), 'abcdef0123456789', 11))
        self.assertNotEqual(a, gate.run_id(Path('D:/ma2/work/lane one'), 'abcdef0123456789', 12))

    def test_concurrent_runs_keep_their_own_logs_and_work(self):
        import threading
        code = ('import pathlib, sys, time; w = pathlib.Path(sys.argv[1]); w.mkdir(parents=True, exist_ok=True); '
                '(w / "test.exe").write_text(sys.argv[2]); time.sleep(0.5); print("token", sys.argv[2], '
                '(w / "test.exe").read_text())')
        recs = {}

        def one(run):
            g = {'name': 'game-c', 'profiles': ['quick'], 'inputs': ['a/**'],
                 'cmd': ['{py}', '-c', code, '{work}/game-tests', run]}
            recs[run] = gate.run_gate(g, self.ctx(run), gate.tree_state(self.repo.root), {}, True)

        ts = [threading.Thread(target=one, args=(r,)) for r in ('runA', 'runB')]
        for t in ts: t.start()
        for t in ts: t.join()
        for run, other in (('runA', 'runB'), ('runB', 'runA')):
            self.assertEqual(recs[run]['status'], 'pass')
            self.assertIn('token %s %s' % (run, run), recs[run]['tail'])     # its own exe, not the other run's
            self.assertNotIn(other, recs[run]['tail'])
            self.assertTrue((self.tmp / 'out' / 'runs' / run / 'logs' / 'game-c.log').is_file())
        self.assertFalse((self.tmp / 'out' / 'logs').exists())               # nothing in the shared folder

    def test_cache_merge_keeps_both_runs(self):
        import threading
        f = self.tmp / 'out' / 'cache' / 'gate-cache.json'
        f.parent.mkdir(parents=True)

        def writer(name):
            for i in range(25):
                gate.save_cache(f, {name: {'hash': str(i), 'status': 'pass'}}, [name])

        ts = [threading.Thread(target=writer, args=(n,)) for n in ('a', 'b', 'c')]
        for t in ts: t.start()
        for t in ts: t.join()
        import json
        d = json.loads(f.read_text(encoding='utf-8'))
        self.assertEqual(sorted(d), ['a', 'b', 'c']); self.assertEqual(d['a']['hash'], '24')
        gate.save_cache(f, {}, ['b'])                                         # a failed gate drops only its entry
        self.assertEqual(sorted(json.loads(f.read_text(encoding='utf-8'))), ['a', 'c'])

    def test_file_lock_is_exclusive(self):
        import threading
        lock, inside, seen = self.tmp / 'x.lock', [], []

        def worker():
            for _ in range(10):
                with gate.file_lock(lock, timeout=30):
                    inside.append(1); seen.append(len(inside)); inside.pop()

        ts = [threading.Thread(target=worker) for _ in range(4)]
        for t in ts: t.start()
        for t in ts: t.join()
        self.assertEqual(len(seen), 40); self.assertEqual(max(seen), 1); self.assertFalse(lock.exists())

    def test_stale_lock_is_taken_over(self):
        lock = self.tmp / 'old.lock'
        lock.write_text('1')
        os.utime(lock, (1, 1))
        with gate.file_lock(lock, timeout=60):
            pass
        self.assertFalse(lock.exists())

    def test_lock_of_a_dead_gate_is_taken_over(self):
        p = subprocess.Popen([sys.executable, '-c', 'pass']); p.wait()
        lock = self.tmp / 'dead.lock'
        lock.write_text(str(p.pid))                                  # fresh file, but its process has ended
        self.assertFalse(gate.pid_alive(p.pid)); self.assertTrue(gate.pid_alive(os.getpid()))
        t0 = __import__('time').time()
        with gate.file_lock(lock, timeout=3600):
            pass
        self.assertLess(__import__('time').time() - t0, 10)

    def test_prune_old_runs(self):
        runs = self.tmp / 'out' / 'runs'
        (runs / 'old').mkdir(parents=True); (runs / 'new').mkdir()
        os.utime(runs / 'old', (1, 1))
        self.assertEqual(gate.prune_runs(self.tmp / 'out'), ['old'])
        self.assertTrue((runs / 'new').is_dir())


class SuitesVerdict(Base):
    def test_verdict(self):
        self.assertEqual(gate.suites_verdict(0, 'x\n39 suites, 0 failed\n'), (True, '39 suites, 0 failed'))
        self.assertFalse(gate.suites_verdict(0, '39 suites, 1 failed: test_v116\n')[0])   # the count wins over exit 0
        self.assertFalse(gate.suites_verdict(1, '39 suites, 0 failed\n')[0])
        self.assertFalse(gate.suites_verdict(0, 'no summary line\n')[0])
        self.assertFalse(gate.suites_verdict(-1, 'a: ok\n[gate] timed out after 1800 s\n')[0])

    def test_gate_step_follows_the_suites(self):
        out = self.tmp / 'out'
        ctx = {'repo': self.repo.root, 'out': out, 'base': 'base', 'base_sha': self.base, 'head_sha': 'h', 'short': 'h',
               'private': None, 'code_id': 'c1', 'logs': out / 'l', 'work': out / 'w'}
        g = {'name': 'py-installer', 'profiles': ['quick'], 'inputs': ['a/**'], 'verdict': 'suites',
             'cmd': ['{py}', '-c', 'print("test_v116: exit 1, FAILED"); print("2 suites, 1 failed: test_v116")']}
        r = gate.run_gate(g, ctx, gate.tree_state(self.repo.root), {}, True)
        self.assertEqual(r['status'], 'fail'); self.assertIn('1 of 2 suites failed', r['summary'])
        entry = [e for e in gate.GATES if e['name'] == 'py-installer'][0]
        self.assertEqual(entry['verdict'], 'suites'); self.assertGreaterEqual(entry['timeout'], 3600)
        self.assertIn('{work}', ' '.join([e for e in gate.GATES if e['name'] == 'game-c'][0]['cmd']))


class RunSuites(Base):
    def test_parallel_verdicts_and_timeout(self):
        import run_suites, io, contextlib, time
        d = self.tmp / 'suites'
        d.mkdir()
        ok = 'import unittest\nclass T(unittest.TestCase):\n    def test_a(self): pass\nunittest.main()\n'
        (d / 'test_ok1.py').write_text('import time; time.sleep(1.0)\n' + ok)
        (d / 'test_ok2.py').write_text('import time; time.sleep(1.0)\n' + ok)
        (d / 'test_ok3.py').write_text('import time; time.sleep(1.0)\n' + ok)
        (d / 'test_swallow.py').write_text(                         # fails, but its runner exits 0
            'import unittest, sys\nclass T(unittest.TestCase):\n    def test_a(self): self.fail("x")\n'
            'unittest.main(exit=False)\nsys.exit(0)\n')
        (d / 'test_hang.py').write_text('import time; time.sleep(60)\n')
        (d / 'test_fake.py').write_text('raise SystemExit(3)\n')   # a helper, never run as a suite
        buf = io.StringIO()
        t0 = time.time()
        with contextlib.redirect_stdout(buf):
            rc = run_suites.main([str(d), '--jobs', '5', '--suite-timeout', '8'])
        secs = time.time() - t0
        text = buf.getvalue()
        self.assertEqual(rc, 1)
        self.assertIn('5 suites, 2 failed: test_hang, test_swallow', text.splitlines()[-1])
        self.assertIn('timed out after 8 s', text)
        self.assertLess(secs, 40)                                   # the hung suite was ended, the others ran beside it
        self.assertNotIn('test_fake', text)
        self.assertEqual(gate.suites_verdict(rc, text)[0], False)

    def test_slow_suites_start_first(self):
        import run_suites
        names = [Path('test_a.py'), Path('test_v115.py'), Path('test_b.py'), Path('test_v117.py')]
        self.assertEqual([p.stem for p in run_suites.order(names)], ['test_v115', 'test_v117', 'test_a', 'test_b'])


if __name__ == '__main__':
    unittest.main()
