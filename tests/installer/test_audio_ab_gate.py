"""1.2.4: the release gate's audio_ab step (tools/release.py): the installed game's native sound against the DSP interpreter.

1.2.2 preview 2 shipped a native mix at 1/256 of its level with a DC offset; every offline proof passed and only a live
comparison caught it. These tests check the comparison on made-up captures (lined up, broken, silent, short), and run the
step itself against a fake game (tests/installer/fake_game_audio.c, built with the MSVC x64 tools when found).
"""
import array, math, shutil, subprocess, sys, tempfile, types, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (never the real %LOCALAPPDATA%\MechAssault2)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / 'tools'))
import release                                             # noqa: E402
sys.path.insert(0, str(HERE))
from test_update_notice import vcvars, NO_WINDOW            # noqa: E402

RATE = 48000


def write_wav(path, samples, sizes=True):
    pcm = array.array('h')
    for v in samples:
        s = max(-32768, min(32767, int(v * 32767)))
        pcm.extend((s, s))
    body = pcm.tobytes()
    n = len(body) if sizes else 0
    head = array.array('I', [0x46464952, n + 36, 0x45564157, 0x20746d66, 16, 0x00020001, 48000, 192000, 0x00100004, 0x61746164, n])
    Path(path).write_bytes(head.tobytes() + body)


def music(seconds, lead=0.0, scale=1.0, dc=0.0, seed=7):
    out = [0.0] * int(lead * RATE)
    x = seed
    for i in range(int(seconds * RATE)):
        t = i / RATE
        step = int(t / 0.7)
        level = 0.0005 if step % 7 == 3 else 0.05 + 0.04 * ((step * 37) % 11) / 10.0
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out.append((level * (math.sin(2 * math.pi * 220 * t) + 0.3 * (x / 2 ** 30 - 1.0))) * scale + dc)
    return out


class Compare(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        d = Path(cls.tmp)
        cls.native = d / 'native.wav'; write_wav(cls.native, music(30))
        cls.interp = d / 'interp.wav'; write_wav(cls.interp, music(30, lead=0.8), sizes=False)
        cls.broken = d / 'broken.wav'; write_wav(cls.broken, music(30, scale=1 / 256, dc=0.03))
        cls.quiet = d / 'quiet.wav'; write_wav(cls.quiet, music(30, scale=1 / 256))
        cls.silent = d / 'silent.wav'; write_wav(cls.silent, [0.0] * (30 * RATE))
        cls.short = d / 'short.wav'; write_wav(cls.short, music(8))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_same_sound_lined_up(self):
        ok, summ, det = release.audio_ab_compare(self.native, self.interp)
        self.assertTrue(ok, (summ, det))
        self.assertIn('+0.8 s', ' '.join(det))

    def test_same_file(self):
        ok, summ, det = release.audio_ab_compare(self.native, self.native)
        self.assertTrue(ok, (summ, det))
        self.assertRegex(summ, r'median 0\.00 dB')

    def test_the_122_preview_fault_fails(self):
        ok, summ, det = release.audio_ab_compare(self.broken, self.interp)
        self.assertFalse(ok, summ)
        self.assertIn('DC offset', summ)

    def test_a_quiet_mix_fails(self):
        ok, summ, det = release.audio_ab_compare(self.quiet, self.interp)
        self.assertFalse(ok, summ)
        self.assertRegex(summ, r'too little sound|levels differ')

    def test_silence_fails(self):
        ok, summ, _ = release.audio_ab_compare(self.silent, self.silent)
        self.assertFalse(ok)
        self.assertIn('too little sound', summ)

    def test_short_capture_fails(self):
        ok, summ, _ = release.audio_ab_compare(self.short, self.interp)
        self.assertFalse(ok)
        self.assertIn('too short', summ)

    def test_step_is_planned_after_ab_fresh(self):
        self.assertIn('audio_ab', release.plan_steps('rc'))
        self.assertNotIn('audio_ab', release.plan_steps('task'))
        self.assertEqual(release.NEEDS['audio_ab'], ['ab_fresh'])
        order = list(release.STEPS)
        self.assertLess(order.index('ab_fresh'), order.index('audio_ab'))


class StepWithFakeGame(unittest.TestCase):
    """st_audio_ab end to end: a fake game in a fake fresh install, the gate's own environment and process handling."""

    @classmethod
    def setUpClass(cls):
        bat = vcvars()
        if not bat:
            raise unittest.SkipTest('MSVC x64 tools not found')
        cls.tmp = Path(tempfile.mkdtemp())
        exe = cls.tmp / 'fake.exe'
        script = cls.tmp / 'build.cmd'
        script.write_text('@echo off\r\ncall "%s" >nul || exit /b 9\r\n'
                          'cl /nologo /W3 /WX /O2 tests\\installer\\fake_game_audio.c /Fo"%s\\\\" /Fe"%s"\r\n' % (bat, cls.tmp, exe),
                          encoding='ascii')
        r = subprocess.run(['cmd', '/d', '/c', str(script)], cwd=REPO, capture_output=True, text=True, creationflags=NO_WINDOW, timeout=600)
        if r.returncode:
            raise AssertionError(r.stdout[-3000:] + r.stderr[-2000:])
        cls.exe = exe

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def gate(self, name, *marks):
        root = self.tmp / name
        dest = root / 'install'; dest.mkdir(parents=True)
        shutil.copy2(self.exe, dest / 'MechAssault 2.exe')
        for m in marks:
            (dest / m).write_text('1')
        g = types.SimpleNamespace(dir=root / 'gate', cfg={'audio_ab_seconds': 4}, guard=9, state={'fresh': {'code': 0, 'dest': dest}})
        g.logs = g.dir / 'logs'; g.logs.mkdir(parents=True)
        g.env = types.MethodType(release.Gate.env, g)
        return g

    def test_pass(self):
        r = release.st_audio_ab(self.gate('good'))
        self.assertEqual(r['status'], 'PASS', r)
        self.assertIn('+0.5 s', ' '.join(r['details']))
        self.assertTrue(all('stopped after' in d for d in r['details'][:2]), r['details'][:2])

    def test_broken_native_mix_fails(self):
        r = release.st_audio_ab(self.gate('broken', 'broken'))
        self.assertEqual(r['status'], 'FAIL', r)
        self.assertIn('DC offset', r['summary'])

    def test_native_never_ran_fails(self):
        r = release.st_audio_ab(self.gate('nolog', 'nolog'))
        self.assertEqual(r['status'], 'FAIL', r)
        self.assertIn('did not load its DSP parameters', r['summary'])

    def test_no_fresh_install_skips(self):
        g = self.gate('skip'); g.state = {}
        self.assertEqual(release.st_audio_ab(g)['status'], 'SKIP')


if __name__ == '__main__':
    unittest.main(verbosity=2)
