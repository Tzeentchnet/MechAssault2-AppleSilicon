"""1.2.3 RaySortGuard (crash report EWLMNY): a collision ray never sorts a collider whose distance is NaN.

Checks the patch set hooks the entry of the ray-hit sort sub_0008E250, the off switch and test hook, and builds + runs the C
unit test tests/game/ray_sort_guard_test.c (a model of the game's sort: a NaN distance runs it off the array before, never
after) when the MSVC x64 tools are found (else that test is skipped).
"""
import json, subprocess, sys, tempfile, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402  (never the real %LOCALAPPDATA%\MechAssault2; first, before any installer import)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
KIT = REPO / 'kit'
SRC = KIT / 'source' / 'game' / 'src'
sys.path.insert(0, str(HERE))
from test_update_notice import vcvars, NO_WINDOW                         # noqa: E402


class RaySortGuard(unittest.TestCase):
    def test_sort_entry_hooked(self):
        ops = json.loads((KIT / 'patches' / 'diff' / 'recomp_0015.c.json').read_text(encoding='utf-8'))
        lines = [l for op in ops for l in op[2] if isinstance(l, str)]
        self.assertIn('uint32_t ma2_ray_sort_guard(uint32_t first, uint32_t last, uint32_t sp);\r\n', lines)
        hook = [l for l in lines if l.lstrip().startswith('esi = ma2_ray_sort_guard(edi, esi, esp);')]
        self.assertEqual(len(hook), 1, lines)
        self.assertEqual([op[1] for op in ops], [0, 0])                     # inserts only: no generated line removed
        man = json.loads((KIT / 'patches' / 'manifest.json').read_text(encoding='utf-8'))
        self.assertIn('recomp_0015.c', man['patched'])
        self.assertNotEqual(man['base']['recomp_0015.c'], man['final']['recomp_0015.c'])

    def test_switch_and_helper(self):
        src = (SRC / 'recomp_manual.c').read_text(encoding='utf-8')
        self.assertIn('dot_env("RECOMP_RAY_SORT_GUARD", 1)', src)
        self.assertIn('getenv("RECOMP_TEST_RAY_SORT_NAN")', src)
        self.assertIn('uint32_t ma2_ray_sort_guard(uint32_t first, uint32_t last, uint32_t sp)', src)
        (SRC / 'ma2_ray_sort_guard.h').read_bytes().decode('ascii')
        self.assertIn('\\n"', src[src.index('[RAY-SORT] %u of %u'):][:400])  # the log line ends with its own line end

    def test_c_unit_test(self):
        bat = vcvars()
        if not bat:
            self.skipTest('MSVC x64 tools not found')
        with tempfile.TemporaryDirectory() as out:
            exe = Path(out) / 'ray_sort_guard_test.exe'
            script = Path(out) / 'build.cmd'
            script.write_text('@echo off\r\ncall "%s" >nul || exit /b 9\r\n'
                              'cl /nologo /W3 /WX tests\\game\\ray_sort_guard_test.c /Fo"%s\\\\" /Fe"%s"\r\n' % (bat, out, exe),
                              encoding='ascii')
            r = subprocess.run(['cmd', '/d', '/c', str(script)], cwd=REPO, capture_output=True, text=True, creationflags=NO_WINDOW,
                               timeout=600)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-2000:])
            r = subprocess.run([str(exe)], capture_output=True, text=True, creationflags=NO_WINDOW, timeout=120)
            self.assertEqual(r.returncode, 0, r.stdout)
            self.assertRegex(r.stdout, r'ray_sort_guard_test: \d+ checks, 0 failed')
            self.assertRegex(r.stdout, r'off the front of the array [1-9]\d* before, 0 after')


if __name__ == '__main__':
    unittest.main(verbosity=2)
