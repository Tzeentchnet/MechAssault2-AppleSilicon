"""1.2.2 fix: dirty-disc screen after the intro on a host volume with large sectors (reports 6TYPEO, TB6ZJS).
The title opens its streaming wave banks and cache copies with FILE_NO_INTERMEDIATE_BUFFERING and reads them in
2048-byte pieces. Passed to Windows as FILE_FLAG_NO_BUFFERING, a volume with 4 KB logical sectors rejects those reads
(ERROR_INVALID_PARAMETER) and XACT's completion check shows the dirty-disc screen. kernel_file.c now opens such files
cached on a volume whose sector is over 512 bytes, and retries a read or write that still fails that way through a
cached reopen. RECOMP_TEST_HOST_SECTOR=N makes the runtime act as if the volume had N-byte sectors.
  - the C test tests/game/host_sector_test.c builds kernel_file.c and passes: as before on this PC's volume, with the
    fault on and the fix on, and (reads) with only the retry on; with the fix off the fault fails the header read exactly as
    the report did (skipped when the MSVC x64 tools are not found).
Run with Python 3.13:  python -B -m unittest test_disc_122
"""
import os, subprocess, sys, tempfile, unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
from test_update_notice import vcvars, NO_WINDOW                             # noqa: E402

REPO = HERE.parents[1]
RT = REPO / 'kit' / 'source' / 'runtime' / 'src'
KF = RT / 'kernel' / 'kernel_file.c'


class Source(unittest.TestCase):
    def test_create_checks_unbuffered_opens(self):
        t = KF.read_text(encoding='utf-8')
        body = t[t.index('NTSTATUS __stdcall xbox_NtCreateFile('):t.index('NTSTATUS __stdcall xbox_NtReadFile(')]
        self.assertIn('if (flags_and_attrs & FILE_FLAG_NO_BUFFERING)', body)
        self.assertIn('file_unbuffered_open_check(', body)

    def test_read_and_write_retry_cached(self):
        t = KF.read_text(encoding='utf-8')
        self.assertEqual(t.count('file_cached_io(FileHandle, 0,'), 1)
        self.assertEqual(t.count('file_cached_io(FileHandle, 1,'), 1)
        self.assertIn('sector <= XBOX_BYTES_PER_SECTOR', t)          # 512-byte volumes open exactly as before


class CTest(unittest.TestCase):
    exe = None
    tmp = None

    @classmethod
    def setUpClass(cls):
        bat = vcvars()
        if not bat:
            return
        cls.tmp = tempfile.TemporaryDirectory()
        out = Path(cls.tmp.name)
        exe = out / 'host_sector_test.exe'
        script = out / 'build.cmd'
        script.write_text('@echo off\r\ncall "%s" >nul || exit /b 9\r\n'
                          'cl /nologo /O1 /W3 /D_CRT_SECURE_NO_WARNINGS /I "%s" tests\\game\\host_sector_test.c '
                          '/Fo"%s\\\\" /Fe"%s"\r\n' % (bat, RT, out, exe), encoding='ascii')
        r = subprocess.run(['cmd', '/d', '/c', str(script)], cwd=REPO, capture_output=True, text=True,
                           creationflags=NO_WINDOW, timeout=600)
        cls.build = r
        cls.exe = exe if r.returncode == 0 else None

    @classmethod
    def tearDownClass(cls):
        if cls.tmp:
            cls.tmp.cleanup()

    def run_case(self, mode, **env):
        if not self.tmp:
            self.skipTest('MSVC x64 tools not found')
        self.assertIsNotNone(self.exe, self.build.stdout[-3000:] + self.build.stderr[-2000:])
        e = {k: v for k, v in os.environ.items() if not k.startswith('RECOMP_')}
        e.update(env)
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([str(self.exe), mode], cwd=d, capture_output=True, text=True, creationflags=NO_WINDOW,
                               timeout=120, env=e)
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-2000:])
        return r

    def test_this_volume_as_before(self):
        self.run_case('ok')

    def test_large_sector_volume_fixed(self):
        r = self.run_case('ok', RECOMP_TEST_HOST_SECTOR='4096')
        self.assertIn('host volume sector 4096 bytes (opened cached)', r.stderr)

    def test_large_sector_volume_retry_only(self):
        # the retry alone covers reads; a write retry needs the title's share mode to allow a second writer
        r = self.run_case('reads', RECOMP_TEST_HOST_SECTOR='4096', RECOMP_HOST_SECTOR_FIX='2')
        self.assertIn('cached retry ok', r.stderr)

    def test_large_sector_volume_without_fix_fails_like_the_report(self):
        r = self.run_case('fail', RECOMP_TEST_HOST_SECTOR='4096', RECOMP_HOST_SECTOR_FIX='0')
        self.assertIn('[FILE] read failed: err=87 len=2048 at 0', r.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
