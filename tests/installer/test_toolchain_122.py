"""1.2.2: the Linux (Wine/Proton) toolchain download, after MA2-7JSHIA and MA2-PTWN24.

1.2.1 chose the archive reader by the name of the file on disk. A download is saved as <archive>.download, so the CMake and
Ninja .zip files went to tarfile and every Proton install stopped with
  "Could not get cmake-3.31.6-windows-x86_64.zip: cmake-3.31.6-windows-x86_64.zip.download could not be read (ReadError: invalid
  header)"
right after the download had finished and its SHA-256 had matched. A ninja.exe or ninja-win.zip the player put in the
Toolchain folder by hand was not looked at either.

These tests run the real download path on file: URLs (download.py reads them like https, without the cache) with small archives
laid out like the pinned ones, and a fake Wine (MA2_TEST_WINE). They check: the reader by published format, verify before open,
a damaged download deleted and fetched once more, an HTML page refused, a copy put in place by hand used when its SHA-256
matches, the stop text, and that Windows never reaches any of it.
"""
import hashlib, io, lzma, os, shutil, sys, tarfile, tempfile, unittest, zipfile
from pathlib import Path
from unittest import mock
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402  (never the real %LOCALAPPDATA%\MechAssault2; first)

HERE = Path(__file__).resolve().parent
KIT = HERE.parents[1] / 'kit'
sys.path.insert(0, str(KIT / 'installer'))
import download, toolchain_fetch as tf, wine_host, install    # noqa: E402

LLVM_FILES = ['bin/clang-cl.exe', 'bin/clang.exe', 'bin/lld-link.exe', 'bin/llvm-rc.exe', 'bin/llvm-mt.exe', 'bin/llvm-lib.exe',
              'lib/clang/18/include/stddef.h', 'LICENSE.TXT']


def sha(b): return hashlib.sha256(b).hexdigest()


def zip_bytes(members):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w', zipfile.ZIP_DEFLATED) as z:
        for n, data in members: z.writestr(n, data)
    return buf.getvalue()


def tar_bytes(members, mode):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode=mode) as t:
        for n, data in members:
            i = tarfile.TarInfo(n); i.size = len(data); t.addfile(i, io.BytesIO(data))
    return buf.getvalue()


class Fake(unittest.TestCase):
    """Small archives shaped like the pinned four, published as file: URLs in a 'server' folder; Toolchain in its own folder."""
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='tc122-'))
        self.server, self.target, self.home = self.tmp / 'server', self.tmp / 'Toolchain', self.tmp / 'home'
        for d in (self.server, self.target, self.home / 'Downloads'): d.mkdir(parents=True)
        self.ninja_exe = b'MZ ninja 1.12.1'
        llvm = tar_bytes([('clang+llvm-x/' + n, b'MZ ' + n.encode()) for n in LLVM_FILES] + [('clang+llvm-x/bin/other.exe', b'no')], 'w:xz')
        cmake = zip_bytes([('cmake-x/bin/cmake.exe', b'MZ cmake'), ('cmake-x/share/cmake-3.31/Modules/a.cmake', b'#'), ('cmake-x/doc/x', b'no')])
        ninja = zip_bytes([('ninja.exe', self.ninja_exe)])
        xwin = tar_bytes([('xwin-x/xwin.exe', b'MZ xwin'), ('xwin-x/README.md', b'r')], 'w:gz')
        self.blobs = {'llvm': llvm, 'cmake': cmake, 'ninja': ninja, 'xwin': xwin}
        names = {'llvm': 'clang+llvm-x.tar.xz', 'cmake': 'cmake-x.zip', 'ninja': 'ninja-win.zip', 'xwin': 'xwin-x.tar.gz'}
        self.spec = {}
        for k, real in tf.SPEC.items():
            if k not in names: self.spec[k] = real; continue
            (self.server / names[k]).write_bytes(self.blobs[k])
            s = dict(real, archive=names[k], sha256=sha(self.blobs[k]), bytes=len(self.blobs[k]),
                     urls=[(self.server / names[k]).as_uri()])
            s['root'] = {'llvm': 'clang+llvm-x', 'cmake': 'cmake-x', 'ninja': '', 'xwin': 'xwin-x'}[k]
            if k == 'ninja': s['loose'] = {'ninja.exe': sha(self.ninja_exe)}
            if k == 'xwin': s['loose'] = {'xwin.exe': sha(b'MZ xwin')}
            self.spec[k] = s
        self.lines = []
        self.patches = [mock.patch.object(tf, 'SPEC', self.spec), mock.patch.dict(os.environ, {'MA2_TEST_WINE': '9.0', 'MA2_TOOLCHAIN_SOURCE': '',
                                                                                              'USERPROFILE': str(self.home)})]
        for p in self.patches: p.start()

    def tearDown(self):
        for p in reversed(self.patches): p.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def log(self, s): self.lines.append(s)

    def lay_out_sdk(self):
        """What xwin lays out (the xwin run itself is not part of these tests)."""
        x = self.target / 'xwin'
        for f in ('crt/include/vcruntime.h', 'sdk/include/um/windows.h', 'sdk/include/ucrt/stdio.h', 'crt/lib/x86_64/msvcrt.lib',
                  'sdk/lib/um/x86_64/kernel32.lib', 'sdk/lib/ucrt/x86_64/ucrt.lib'):
            (x / f).parent.mkdir(parents=True, exist_ok=True); (x / f).write_bytes(b'x')


class Reader(Fake):
    def test_zip_saved_as_download_is_read_as_zip(self):
        """The exact 1.2.1 failure: the real name on disk is ninja-win.zip.download."""
        a = self.target / 'ninja-win.zip.download'; a.write_bytes(self.blobs['ninja'])
        tf.unpack(a, self.spec['ninja'], self.target / 'ninja')
        self.assertEqual((self.target / 'ninja' / 'ninja.exe').read_bytes(), self.ninja_exe)

    def test_tar_xz_and_gz_saved_under_any_name(self):
        for k in ('llvm', 'xwin'):
            a = self.target / ('cache-entry-%s.bin' % k); a.write_bytes(self.blobs[k])
            tf.unpack(a, self.spec[k], self.target / self.spec[k]['dest'])
        self.assertTrue((self.target / 'llvm' / 'bin' / 'clang-cl.exe').is_file())
        self.assertFalse((self.target / 'llvm' / 'bin' / 'other.exe').exists())
        self.assertTrue((self.target / 'xwin-tool' / 'xwin.exe').is_file())

    def test_format_comes_from_the_pins(self):
        for k, f, magic in (('llvm', 'tar', b'\xfd7zXZ'), ('cmake', 'zip', b'PK'), ('ninja', 'zip', b'PK'), ('xwin', 'tar', b'\x1f\x8b')):
            real = toolchain_real()[k]
            self.assertEqual(tf.archive_format(real), f, k)
            self.assertTrue(tf.MAGIC[Path(real['archive']).suffix.lower()].startswith(magic), k)
    def test_sha_checked_before_the_file_is_opened(self):
        a = self.target / 'ninja-win.zip.download'; a.write_bytes(self.blobs['ninja'][:-10])      # a partial file
        with mock.patch.object(tf.zipfile, 'ZipFile', side_effect=AssertionError('opened before the SHA-256 check')), \
                mock.patch.object(tf.tarfile, 'open', side_effect=AssertionError('opened before the SHA-256 check')):
            with self.assertRaises(tf.BadFile): tf.unpack(a, self.spec['ninja'], self.target / 'ninja')
        self.assertFalse((self.target / 'ninja').exists())


class Download(Fake):
    def test_the_reported_install_now_completes(self):
        """MA2-PTWN24 / MA2-7JSHIA: LLVM (.tar.xz), then CMake and Ninja (.zip), all downloaded; 1.2.1 stopped at CMake."""
        self.lay_out_sdk()
        tf.ensure(self.target, log=self.log)
        self.assertEqual(wine_host.toolchain_missing(self.target), [])
        self.assertEqual((self.target / 'ninja' / 'ninja.exe').read_bytes(), self.ninja_exe)
        self.assertEqual([p.name for p in self.target.iterdir() if p.is_file()], [])            # no .download / .part left
        self.assertFalse(any('not used' in l for l in self.lines), self.lines)

    def test_html_page_is_refused_with_what_to_do(self):
        (self.server / 'ninja-win.zip').write_bytes(b'<!DOCTYPE html><html><body>Sign in to the network</body></html>')
        with self.assertRaises(tf.FetchError) as c:
            tf._download(self.spec['ninja'], self.target, self.log, lambda: False)
        msg = str(c.exception)
        self.assertIn('a web page instead of the file', msg)
        self.assertIn('download %s yourself' % self.spec['ninja']['urls'][0], msg)
        self.assertIn('in %s, then press Resume' % self.target, msg)
        self.assertFalse(any(p.name.startswith('ninja-win.zip.download') for p in self.target.iterdir()))

    def test_damaged_download_is_deleted_and_fetched_once_more(self):
        good, calls = self.blobs['ninja'], []
        real_fetch = download.fetch
        def flaky(url, out, *a, **kw):
            calls.append(url)
            r = real_fetch(url, out, *a, **kw)
            if len(calls) == 1: Path(out).write_bytes(good[:len(good) // 2])         # the first copy arrives damaged
            return r
        with mock.patch.object(download, 'fetch', flaky):
            tf._download(self.spec['ninja'], self.target, self.log, lambda: False)
        self.assertEqual(len(calls), 2)
        self.assertTrue(any('downloading it once more' in l for l in self.lines), self.lines)
        self.assertEqual((self.target / 'ninja' / 'ninja.exe').read_bytes(), self.ninja_exe)
        self.assertFalse((self.target / 'ninja-win.zip.download').exists())

    def test_damaged_twice_stops_with_what_to_do(self):
        (self.server / 'ninja-win.zip').write_bytes(self.blobs['ninja'][:-7])          # the server keeps sending a cut file
        with self.assertRaises(tf.FetchError) as c:
            tf._download(self.spec['ninja'], self.target, self.log, lambda: False)
        self.assertEqual(sum('downloading file:' in l for l in self.lines), 2)            # once more, not forever
        msg = str(c.exception)
        self.assertIn('its SHA-256 differs', msg); self.assertIn('yourself and put it, unchanged, in', msg)
        self.assertFalse((self.target / 'ninja-win.zip.download').exists())
        self.assertFalse((self.target / 'ninja').exists())

    def test_leftover_download_from_an_earlier_run_is_not_read(self):
        (self.target / 'ninja-win.zip.download').write_bytes(b'junk'); (self.target / 'ninja-win.zip.download.part').write_bytes(b'junk')
        tf._download(self.spec['ninja'], self.target, self.log, lambda: False)
        self.assertEqual(sorted(p.name for p in self.target.iterdir()), ['ninja'])


class Placed(Fake):
    """A copy the player put in place by hand (MA2-7JSHIA: 'I have manually placed both ninja.exe and ninja-win.zip')."""
    def no_network(self):
        return mock.patch.object(download, 'fetch', side_effect=AssertionError('downloaded although a good copy was in place'))

    def test_archive_in_the_toolchain_folder(self):
        (self.target / 'ninja-win.zip').write_bytes(self.blobs['ninja'])
        with self.no_network(): self.assertTrue(tf._placed(self.spec['ninja'], self.target, self.log, lambda: False))
        self.assertEqual((self.target / 'ninja' / 'ninja.exe').read_bytes(), self.ninja_exe)
        self.assertTrue((self.target / 'ninja-win.zip').is_file())                     # the player's file stays

    def test_archive_in_the_part_folder(self):
        (self.target / 'cmake').mkdir(); (self.target / 'cmake' / 'cmake-x.zip').write_bytes(self.blobs['cmake'])
        self.assertTrue(tf._placed(self.spec['cmake'], self.target, self.log, lambda: False))
        self.assertTrue((self.target / 'cmake' / 'bin' / 'cmake.exe').is_file())
        self.assertTrue((self.target / 'cmake' / 'share' / 'cmake-3.31' / 'Modules' / 'a.cmake').is_file())
        self.assertFalse((self.target / 'cmake-x.zip.placed').exists())

    def test_archive_in_downloads(self):
        (self.home / 'Downloads' / 'clang+llvm-x.tar.xz').write_bytes(self.blobs['llvm'])
        self.assertTrue(tf._placed(self.spec['llvm'], self.target, self.log, lambda: False))
        self.assertTrue((self.target / 'llvm' / 'bin' / 'lld-link.exe').is_file())

    def test_ninja_exe_itself(self):
        (self.target / 'ninja.exe').write_bytes(self.ninja_exe)
        self.assertTrue(tf._placed(self.spec['ninja'], self.target, self.log, lambda: False))
        self.assertEqual((self.target / 'ninja' / 'ninja.exe').read_bytes(), self.ninja_exe)
        self.assertTrue((self.target / 'ninja.exe').is_file())

    def test_wrong_files_are_not_used_and_left_alone(self):
        (self.target / 'ninja-win.zip').write_bytes(b'PK\x03\x04 something else')
        (self.target / 'ninja.exe').write_bytes(b'MZ another ninja')
        self.assertFalse(tf._placed(self.spec['ninja'], self.target, self.log, lambda: False))
        self.assertFalse((self.target / 'ninja').exists())
        self.assertTrue((self.target / 'ninja-win.zip').is_file() and (self.target / 'ninja.exe').is_file())
        self.assertEqual(sum('its SHA-256 differs); not used' in l for l in self.lines), 2, self.lines)

    def test_no_loose_files_for_folder_parts(self):
        (self.target / 'cmake.exe').write_bytes(b'MZ cmake')               # cmake needs its share\ folder: never taken alone
        self.assertFalse(tf._placed(self.spec['cmake'], self.target, self.log, lambda: False))

    def test_ensure_uses_the_placed_copies_then_downloads_the_rest(self):
        """The 7JSHIA folder: LLVM and CMake done, ninja.exe and ninja-win.zip put in the Toolchain folder by hand."""
        self.lay_out_sdk()
        for k in ('llvm', 'cmake'): tf.unpack(self.server / self.spec[k]['archive'], self.spec[k], self.target / self.spec[k]['dest'])
        (self.target / 'ninja-win.zip').write_bytes(self.blobs['ninja']); (self.target / 'ninja.exe').write_bytes(self.ninja_exe)
        with self.no_network(): tf.ensure(self.target, log=self.log)
        self.assertEqual(wine_host.toolchain_missing(self.target), [])

    def test_xwin_tool_placed(self):
        (self.home / 'Downloads' / 'xwin.exe').write_bytes(b'MZ xwin')
        for k in ('llvm', 'cmake', 'ninja'): tf.unpack(self.server / self.spec[k]['archive'], self.spec[k], self.target / self.spec[k]['dest'])
        ran = []
        def xwin(target, log, cancelled):
            ran.append((Path(target) / 'xwin-tool' / 'xwin.exe').read_bytes()); self.lay_out_sdk()
        with self.no_network(), mock.patch.object(tf, 'run_xwin', xwin): tf.ensure(self.target, log=self.log)
        self.assertEqual(ran, [b'MZ xwin'])


def toolchain_real():
    import json
    return json.loads((KIT / 'installer' / 'data' / 'toolchain.json').read_text(encoding='utf-8'))


class Pins(unittest.TestCase):
    def test_loose_hashes_are_pinned_for_one_file_parts_only(self):
        spec = toolchain_real()
        for k in ('ninja', 'xwin'):
            self.assertEqual(sorted(spec[k]['loose']), sorted(spec[k]['take']), k)
            for v in spec[k]['loose'].values(): self.assertRegex(v, r'^[0-9a-f]{64}$')
        for k in ('llvm', 'cmake'): self.assertNotIn('loose', spec[k])

    def test_loose_hash_matches_the_pinned_archive_when_at_hand(self):
        """With MA2_TOOLCHAIN_SOURCE (the pinned archives): ninja.exe / xwin.exe inside them hash to the 'loose' values."""
        src = os.environ.get('MA2_TOOLCHAIN_SOURCE', '').strip()
        if not src: self.skipTest('MA2_TOOLCHAIN_SOURCE not set')
        spec = toolchain_real()
        z = Path(src) / spec['ninja']['archive']
        if z.is_file():
            self.assertEqual(sha(z.read_bytes()), spec['ninja']['sha256'])
            with zipfile.ZipFile(z) as zf: self.assertEqual(sha(zf.read('ninja.exe')), spec['ninja']['loose']['ninja.exe'])
        t = Path(src) / spec['xwin']['archive']
        if t.is_file():
            self.assertEqual(sha(t.read_bytes()), spec['xwin']['sha256'])
            with tarfile.open(t) as tt:
                m = tt.getmember(spec['xwin']['root'] + '/xwin.exe')
                self.assertEqual(sha(tt.extractfile(m).read()), spec['xwin']['loose']['xwin.exe'])


class OnWindows(unittest.TestCase):
    """Real Windows builds with MSVC: the Build Tools path never reaches toolchain_fetch."""
    def test_build_tools_on_windows_never_fetch_the_linux_toolchain(self):
        tmp = Path(tempfile.mkdtemp(prefix='tc122w-'))
        try:
            with mock.patch.dict(os.environ, {'MA2_TEST_WINE': '', 'MA2_TOOLCHAIN': ''}), \
                    mock.patch.object(tf, 'ensure', side_effect=AssertionError('Linux toolchain fetched on Windows')), \
                    mock.patch.object(install, 'build_tools_urls', lambda: []):
                self.assertFalse(wine_host.use_clang())
                with self.assertRaises(install.Stop) as c:
                    install.install_build_tools(tmp, lambda s: None)
                self.assertIn('Microsoft C++ Build Tools', str(c.exception))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    unittest.main()
