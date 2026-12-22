"""task/atomic-writes: the installer's state and settings files are written whole (install.write_whole).

    py -3.13 tests/installer/test_atomic_writes.py

write_whole writes a temporary file in the same folder, flushes it to the disk (fsync) and renames it over the file
(os.replace). The bytes must be exactly what Path.write_text wrote before (text mode, the same line endings), a failure at
any stage must keep the old file and leave no temporary file, and the files the installer and the game read back (the
player's pc_settings.ini merge, installer.json, the install stamp, the manifest, previous.json, state.json, cache.json, the
FMV config) must all go through it.
"""
import os, re, sys, tempfile, unittest
from pathlib import Path
from unittest import mock
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import isolate                                             # noqa: E402  (never the real %LOCALAPPDATA%\MechAssault2; first)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / 'kit' / 'installer'))
import install                                             # noqa: E402


class WriteWhole(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def leftovers(self):
        return sorted(p.name for p in self.dir.glob('*.tmp'))

    def test_same_bytes_as_write_text(self):
        text = '[Display]\nWindowWidth=1280\n\n[Input]\nKeyboard=1\nName=été ゲーム\n'
        a, b = self.dir / 'a.ini', self.dir / 'b.ini'
        a.write_text(text, encoding='utf-8')
        install.write_whole(b, text)
        self.assertEqual(a.read_bytes(), b.read_bytes())
        install.write_whole(b, b'\x00\x01raw\r\n')
        self.assertEqual(b.read_bytes(), b'\x00\x01raw\r\n')
        self.assertEqual(self.leftovers(), [])

    def test_replaces_and_flushes(self):
        f = self.dir / 'state.json'
        f.write_text('{"old": 1}', encoding='utf-8')
        with mock.patch.object(install.os, 'fsync', wraps=os.fsync) as fsync:
            install.write_whole(f, '{"new": 2}')
        self.assertEqual(f.read_text(encoding='utf-8'), '{"new": 2}')
        self.assertEqual(fsync.call_count, 1)                       # on the disk before the rename

    def test_failures_keep_the_old_file(self):
        f = self.dir / 'pc_settings.ini'
        f.write_text('[Display]\nVSync=1\n', encoding='utf-8')
        old = f.read_bytes()
        disk_full = OSError(28, 'No space left on device')
        for stage, patch in (('write', mock.patch.object(install, 'open', side_effect=disk_full, create=True)),
                             ('flush', mock.patch.object(install.os, 'fsync', side_effect=disk_full)),
                             ('rename', mock.patch.object(install.os, 'replace', side_effect=OSError(5, 'Access is denied')))):
            with self.subTest(stage=stage), patch:
                with self.assertRaises(OSError):
                    install.write_whole(f, '[Display]\nVSync=0\n' * 1000)
                self.assertEqual(f.read_bytes(), old)
                self.assertEqual(self.leftovers(), [])

    def test_a_held_file_is_retried(self):
        f = self.dir / 'installer.json'
        f.write_text('{}', encoding='utf-8')
        real, calls = os.replace, []

        def flaky(a, b):
            calls.append(1)
            if len(calls) < 3: raise PermissionError(13, 'being used by another process')
            return real(a, b)
        with mock.patch.object(install.os, 'replace', side_effect=flaky), mock.patch.object(install.time, 'sleep'):
            install.write_whole(f, '{"dest": "x"}')
        self.assertEqual(f.read_text(encoding='utf-8'), '{"dest": "x"}')
        self.assertEqual(len(calls), 3)
        self.assertEqual(self.leftovers(), [])

    def test_crash_mid_write_leaves_old_or_new(self):
        """A child writes the file in a loop and is killed at random moments: the file is always one whole version."""
        import random, subprocess, time
        f = self.dir / 'pc_settings.ini'
        child = ('import sys; sys.path.insert(0, %r); import install\n'
                 'n = 0\n'
                 'while True:\n'
                 '    n += 1; install.write_whole(%r, ("[Bindings]\\n" + "Key=%%d\\n" %% n * 20000))\n'
                 % (str(REPO / 'kit' / 'installer'), str(f)))
        install.write_whole(f, '[Bindings]\n' + 'Key=0\n' * 20000)
        env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
        versions = set()
        for _ in range(6):
            p = subprocess.Popen([sys.executable, '-c', child], env=env, creationflags=0x08000000,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(0.8 + random.random() * 1.2)
            p.kill(); p.wait(10)                                            # this test's own child only
            lines = f.read_text(encoding='utf-8').splitlines()
            self.assertEqual(lines[0], '[Bindings]')
            self.assertEqual(len(lines), 20001)
            self.assertEqual(len(set(lines[1:])), 1, 'one whole version')
            versions.add(lines[1])
            for t in self.dir.glob('*.tmp'): t.unlink()                     # a killed write leaves its temporary file
        self.assertTrue(versions - {'Key=0'}, 'the child completed writes between the kills')


class Sites(unittest.TestCase):
    def test_files_read_back_are_written_whole(self):
        src = (REPO / 'kit' / 'installer' / 'install.py').read_text(encoding='utf-8')
        for name in ("'installer.json'", 'precheck.STAMP', 'MANIFEST', 'PREVIOUS_JSON', "'state.json'", 'CACHE_FILE',
                     "'config.json'", 'write_whole(live, new)', 'write_whole(ini, new)'):
            self.assertRegex(src, r'write_whole\([^\n]*%s' % re.escape(name.replace('write_whole(', '')), name)
        for name in ("'installer.json'", 'precheck.STAMP', 'MANIFEST', 'PREVIOUS_JSON', "'state.json'", "'config.json'"):
            self.assertNotRegex(src, r'%s\)?\.write_text\(' % re.escape(name), name + ' still written in place')
        self.assertNotIn('live.write_text(', src)


if __name__ == '__main__':
    unittest.main(verbosity=2)
