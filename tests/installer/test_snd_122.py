"""1.2.2 (PLAN-1.2.2 item 7): native sound on 1.x.
  - the installer makes pc_assets/dsp_params.ndsp from the player's disc in the "Building the PC menus" step
    (Installer.sound_params, kit/installer/dsp_extract.py); an unknown disc, a missing file or any error leaves no file
    (and no .tmp) and never stops the install;
  - the file is in the install manifest (pc_assets is), so Update / Repair put it back like the other pc_assets files;
  - with the test disc (MA2_TEST_GAME_FILES): the step writes a valid NDSP v3 file, the same bytes twice;
  - the runtime: main.c points RECOMP_APU_DSP_PARAMS at the overlay folder's dsp_params.ndsp unless it is set, and
    native sound is on unless RECOMP_APU_NATIVE_DSP=0 or [Audio] NativeDsp=0 (the kill switch; dsp_native.c,
    apu_dsp_runtime.c), and the low thread plan keeps the DSP thread high while native GP runs;
  - the C unit tests tests/game/dsp_native_test.c and tests/game/apu_frame_capture_test.c build and pass (when the MSVC
    x64 tools are found; else they are skipped).
Nothing here touches the real %LOCALAPPDATA% or C:\\Games. Run with Python 3.13:  python -B test_snd_122.py
"""
import os, re, struct, subprocess, sys, tempfile, unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
sys.path.insert(0, str(HERE.parents[1] / 'kit' / 'installer'))
import install                                                               # noqa: E402
import dsp_extract                                                           # noqa: E402
from test_update_notice import vcvars, NO_WINDOW                             # noqa: E402

REPO = HERE.parents[1]
SRC = REPO / 'kit' / 'source'
RT = SRC / 'runtime' / 'src'


def game_files():
    p = os.environ.get('MA2_TEST_GAME_FILES')
    return Path(p) if p and (Path(p) / 'ma2.xbe').is_file() and (Path(p) / 'movies.mgf').is_file() else None


class FakeInstaller:
    """Just what Installer.sound_params reads."""
    def __init__(self, dest):
        self.dest = Path(dest); self.lines = []

    def log(self, s):
        self.lines.append(s)


def run_step(dest):
    inst = FakeInstaller(dest)
    out = Path(dest) / 'pc_assets'; out.mkdir(parents=True, exist_ok=True)
    install.Installer.sound_params(inst, out)
    return out, inst.lines


class InstallerStep(unittest.TestCase):
    def test_assets_step_calls_it(self):
        src = Path(install.__file__).read_text(encoding='utf-8')
        body = src[src.index('    def assets(self):'):src.index('    def sound_params(self, out):')]
        self.assertIn('self.sound_params(out)', body)
        self.assertEqual(install.NDSP_FILE, 'dsp_params.ndsp')

    def test_no_disc_files_no_file(self):
        with tempfile.TemporaryDirectory() as d:
            out, lines = run_step(d)                       # no game_files at all
            self.assertEqual(sorted(p.name for p in out.iterdir()), [])
            self.assertTrue(any('not made' in s or 'not the known ones' in s for s in lines), lines)

    def test_unknown_disc_no_file(self):
        with tempfile.TemporaryDirectory() as d, mock.patch.object(dsp_extract, 'extract_dsp_params', return_value=False):
            out, lines = run_step(d)
            self.assertEqual(sorted(p.name for p in out.iterdir()), [])
            self.assertTrue(any('not the known ones' in s for s in lines), lines)

    def test_error_leaves_nothing_and_never_raises(self):
        def half_then_fail(xbe, mgf, path):
            Path(path).write_bytes(b'NDSP partial'); raise ValueError('damaged')
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'pc_assets').mkdir()
            (Path(d) / 'pc_assets' / 'dsp_params.ndsp').write_bytes(b'old file')        # an earlier install's file goes too
            with mock.patch.object(dsp_extract, 'extract_dsp_params', side_effect=half_then_fail):
                out, lines = run_step(d)
            self.assertEqual(sorted(p.name for p in out.iterdir()), [])
            self.assertTrue(any('ValueError' in s for s in lines), lines)

    def test_success_writes_and_replaces(self):
        def ok(xbe, mgf, path):
            Path(path).write_bytes(b'new params'); return True
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'pc_assets').mkdir()
            (Path(d) / 'pc_assets' / 'dsp_params.ndsp').write_bytes(b'old file')
            with mock.patch.object(dsp_extract, 'extract_dsp_params', side_effect=ok) as m:
                out, lines = run_step(d)
            self.assertEqual(sorted(p.name for p in out.iterdir()), ['dsp_params.ndsp'])
            self.assertEqual((out / 'dsp_params.ndsp').read_bytes(), b'new params')
            xbe, mgf, _ = m.call_args.args
            self.assertEqual((Path(xbe).name, Path(mgf).name), ('ma2.xbe', 'movies.mgf'))
            self.assertEqual(Path(xbe).parent, Path(d) / 'game_files')

    def test_in_the_manifest(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'pc_assets').mkdir()
            (Path(d) / 'pc_assets' / 'dsp_params.ndsp').write_bytes(b'x')
            (Path(d) / 'MechAssault 2.exe').write_bytes(b'x')
            self.assertIn('pc_assets/dsp_params.ndsp', install.manifest_files(d))

    @unittest.skipUnless(game_files(), 'MA2_TEST_GAME_FILES (a folder with ma2.xbe and movies.mgf) not set')
    def test_real_disc(self):
        real = game_files()
        if real.name.lower() != 'game_files': self.skipTest('MA2_TEST_GAME_FILES must be a folder named game_files')
        got = []
        for _ in range(2):
            with tempfile.TemporaryDirectory() as d:
                inst = FakeInstaller(real.parent); out = Path(d) / 'pc_assets'; out.mkdir()   # reads the disc, writes only in d
                install.Installer.sound_params(inst, out)
                f = out / 'dsp_params.ndsp'
                self.assertTrue(f.is_file(), inst.lines)
                data = f.read_bytes()
                self.assertEqual(struct.unpack_from('<II', data), (dsp_extract.NDSP_MAGIC, dsp_extract.NDSP_VERSION))
                self.assertFalse((out / 'dsp_params.ndsp.tmp').exists())
                got.append(data)
        self.assertEqual(got[0], got[1])


class Runtime(unittest.TestCase):
    def test_main_points_at_the_overlay(self):
        main = (SRC / 'game' / 'src' / 'main.c').read_text(encoding='utf-8')
        i = main.index('_putenv_s("RECOMP_GAME_OVERLAY"')
        j = main.index('if(!getenv("RECOMP_APU_DSP_PARAMS"))')
        self.assertLess(i, j)
        self.assertIn('"%s\\\\dsp_params.ndsp",getenv("RECOMP_GAME_OVERLAY")', main[j:j + 400])

    def test_native_is_on_with_a_kill_switch(self):
        c = (RT / 'apu' / 'native' / 'dsp_native.c').read_text(encoding='utf-8')
        self.assertRegex(c, r'getenv\("RECOMP_APU_NATIVE_DSP"\);\s*ctx->enabled = !\(sw && \*sw && atoi\(sw\) == 0\);')
        r = (RT / 'apu' / 'apu_dsp_runtime.c').read_text(encoding='utf-8')
        self.assertIn('pc_switch("RECOMP_APU_NATIVE_DSP","Audio","NativeDsp",1)', r)
        # while native GP runs, the low plan keeps the DSP thread high (the mixer must not wait on its wake-up)
        self.assertIn('g_dsp_prio_high||dsp_native_keeps_high()', r)

    def test_no_program_constants_in_native(self):
        for p in sorted((RT / 'apu' / 'native').glob('*.c')):
            t = p.read_text(encoding='utf-8')
            self.assertIsNone(re.search(r'wbuf\[[0-9]+u?\s*[\]+]', t), p.name)
            self.assertNotIn('static const', t, p.name)


class CUnitTests(unittest.TestCase):
    def c_test(self, name, sources=()):
        bat = vcvars()
        if not bat:
            self.skipTest('MSVC x64 tools not found')
        with tempfile.TemporaryDirectory() as out:
            exe = Path(out) / (name + '.exe')
            script = Path(out) / 'build.cmd'
            srcs = ' '.join('"%s"' % s for s in sources)
            script.write_text('@echo off\r\ncall "%s" >nul || exit /b 9\r\n'
                              'cl /nologo /O1 /W3 /D_CRT_SECURE_NO_WARNINGS /I "%s" /I "%s" tests\\game\\%s.c %s /Fo"%s\\\\" /Fe"%s"\r\n'
                              % (bat, SRC / 'game' / 'src', RT, name, srcs, out, exe), encoding='ascii')
            r = subprocess.run(['cmd', '/d', '/c', str(script)], cwd=REPO, capture_output=True, text=True, creationflags=NO_WINDOW,
                               timeout=600)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-2000:])
            env = dict(os.environ, TEMP=out, TMP=out)
            r = subprocess.run([str(exe)], cwd=out, capture_output=True, text=True, creationflags=NO_WINDOW, timeout=120, env=env)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-2000:])

    def test_dsp_native(self):
        self.c_test('dsp_native_test', [RT / 'apu' / 'native' / n for n in
                                        ('dsp_params.c', 'dsp_blocks.c', 'dsp_reverb.c', 'dsp_ep_mix.c', 'dsp_native.c')])

    def test_apu_frame_capture(self):
        self.c_test('apu_frame_capture_test')


if __name__ == '__main__':
    unittest.main(verbosity=2)
