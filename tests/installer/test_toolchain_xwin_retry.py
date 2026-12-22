"""1.2.7: a retry of the xwin step after a failed one (player report MA2-6AMCFN, SteamOS + Proton).

run_xwin never cleared target/xwin. A partial folder from an earlier stopped or failed run made xwin's splat stop on its
SDK-version link ("os error 183", the file exists) on every retry, so Resume could never get past it. The step now lays the
folder out fresh each time (and xwin's unpack scratch), keeping xwin's checked downloads for the retry.

xwin itself is a fake here: a Popen stand-in that fails as the real one did when its output folder already holds the link.
"""
import io, os, shutil, sys, tempfile, unittest
from pathlib import Path
from unittest import mock
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (never the real %LOCALAPPDATA%\MechAssault2; first)

KIT = Path(__file__).resolve().parents[2] / 'kit'
sys.path.insert(0, str(KIT / 'installer'))
import toolchain_fetch as tf                                # noqa: E402


class FakeXwin:
    """Popen stand-in: reads --output and --cache-dir, fails like xwin 0.10 when the SDK-version link is already there."""
    def __init__(self, args, **kw):
        out = Path(args[args.index('--output') + 1]); cache = Path(args[args.index('--cache-dir') + 1])
        link = out / 'sdk' / 'include' / '10.0.26100'
        if link.exists() or (cache / 'unpack' / 'half').exists():
            self.stdout, self.returncode = io.BytesIO(b'Error: Cannot create a file when that file already exists. (os error 183)\n'), 1
            return
        link.mkdir(parents=True); (out / 'crt').mkdir(); (cache / 'dl').mkdir(parents=True, exist_ok=True)
        (cache / 'dl' / 'pkg.vsix').write_bytes(b'pkg')
        self.stdout, self.returncode = io.BytesIO(b'done\n'), 0

    def wait(self): return self.returncode
    def kill(self): pass


class XwinRetry(unittest.TestCase):
    def setUp(self):
        self.target = Path(tempfile.mkdtemp(prefix='xwinretry-'))
        (self.target / tf.SPEC['xwin']['dest']).mkdir()
        (self.target / tf.SPEC['xwin']['dest'] / 'xwin.exe').write_bytes(b'MZ')
        self.lines = []
        self.popen = mock.patch.object(tf.subprocess, 'Popen', FakeXwin); self.popen.start()

    def tearDown(self):
        self.popen.stop(); shutil.rmtree(self.target, ignore_errors=True)

    def run_xwin(self): tf.run_xwin(self.target, self.lines.append, lambda: False)

    def leftover(self):
        """What the failed earlier run left: the half-made output with its link, half an unpack, one checked download."""
        (self.target / 'xwin' / 'sdk' / 'include' / '10.0.26100').mkdir(parents=True)
        (self.target / 'xwin' / 'sdk' / 'include' / 'stray.h').write_bytes(b'x')
        (self.target / 'xwin-cache' / 'unpack' / 'half').mkdir(parents=True)
        (self.target / 'xwin-cache' / 'dl').mkdir(parents=True)
        (self.target / 'xwin-cache' / 'dl' / 'kept.vsix').write_bytes(b'kept')

    def test_the_reported_retry_now_completes(self):
        self.leftover()
        self.run_xwin()
        self.assertTrue((self.target / 'xwin' / 'crt').is_dir())
        self.assertFalse((self.target / 'xwin' / 'sdk' / 'include' / 'stray.h').exists())

    def test_the_old_behaviour_fails_on_the_leftover(self):
        """Guard on the fake itself: without clearing, the leftover stops xwin as the player saw."""
        self.leftover()
        with mock.patch.object(tf, '_clear', lambda folder, log: None):
            with self.assertRaises(tf.FetchError) as e: self.run_xwin()
        self.assertIn('os error 183', str(e.exception))

    def test_first_run_unchanged(self):
        self.run_xwin()
        self.assertTrue((self.target / 'xwin' / 'crt').is_dir())
        self.assertFalse((self.target / 'xwin-cache').exists())     # removed after a good run, as before

    def test_folder_that_will_not_delete_is_moved_aside(self):
        self.leftover()
        real = shutil.rmtree
        calls = []
        def stubborn(p, ignore_errors=False, **kw):
            calls.append(Path(p).name)
            if Path(p).name == 'xwin' and calls.count('xwin') == 1: return      # first try: the folder stays
            real(p, ignore_errors=True)
        with mock.patch.object(tf.shutil, 'rmtree', stubborn): self.run_xwin()
        self.assertTrue((self.target / 'xwin' / 'crt').is_dir())
        self.assertTrue(any('moved aside' in l for l in self.lines))
        self.assertFalse((self.target / 'xwin.old1').exists())

    def test_folder_that_cannot_go_stops_with_what_to_do(self):
        self.leftover()
        with mock.patch.object(tf.shutil, 'rmtree', lambda p, ignore_errors=False, **kw: None), \
             mock.patch.object(tf.os, 'replace', mock.Mock(side_effect=PermissionError(13, 'in use'))):
            with self.assertRaises(tf.FetchError) as e: self.run_xwin()
        self.assertIn('could not be deleted', str(e.exception))
        self.assertIn('Try again', str(e.exception))


if __name__ == '__main__':
    unittest.main()
