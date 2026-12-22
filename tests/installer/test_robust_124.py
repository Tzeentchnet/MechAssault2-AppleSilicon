"""1.2.4: the installer on unusual PCs. One class per case; each test says what 1.2.3 did when it differs.

  Paths      spaces, non-ASCII, over 260 characters: install folder and disc folder. NEW: a folder path too long for the game
             (the game keeps paths in 260-character buffers: from a 225-character folder it stops at start, from 200 it runs)
             is refused by the folder check and by the engine (kind 'folder', code 'toolong'), 155 without Windows' long paths.
  Locale     a German locale and decimal comma: failure kinds come from codes, not English words. NEW: MSVC's C1085 and the
             linker's LNK1180 / LNK1201 (disk full) read as disk_full in every language (1.2.3: compile_error), and a
             disk-full build is not retried in a plain folder as a "path error".
  OneDrive   Documents redirected into OneDrive: the scenarios folder follows it; an install folder inside OneDrive is warned.
  Disk full  NEW: the drive filling up while copying a disc folder is disk_full (1.2.3: 'disc', "Is it a complete copy of the
             disc?", which sent the player back to choose the disc again), and in any other step disk_full (1.2.3: a raw
             OSError, "Something went wrong").
  VS parts   a Visual Studio without the CMake tools or the Windows SDK names what to add; only the CMake tools are added for you.
  FFmpeg     a download cut off partway is fetched again; no internet with FFmpeg already on this PC (work folder, the download
             cache of an earlier install, or the zip in the install folder) needs no download; a cut-off zip in the install
             folder is skipped with what to do.
  Locked     NEW: read-only or briefly locked files in the installer's own folders no longer stop a step (1.2.3: WinError 5 / 32,
             "Something went wrong"); state.json held by antivirus for a moment is waited for; a blocked file is access_denied.
  4c / 8 GB  2 parallel compiles at most, 3 shader build threads.
  Re-run     over a half-finished install: steps whose result is gone run again; NEW: a damaged state.json that is valid JSON
             but not the expected shape starts the steps again (1.2.3: AttributeError / KeyError, "Something went wrong").
  Disc case  a folder dump and an image file with odd upper/lower case are accepted (the real disc is used when at hand).

Nothing here touches the real %LOCALAPPDATA% or C:\\Games; every path is under tests/tmp. Python 3.13:
    py -3.13 -B -m unittest test_robust_124
"""
import ctypes, errno, http.server, json, locale, msvcrt, os, shutil, stat, sys, tempfile, threading, time, unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
REPO = HERE.parents[1]
WORK = HERE.parent
sys.path.insert(0, str(REPO / 'kit' / 'installer'))
import precheck, install, ffmpeg_fetch, shader_seed                          # noqa: E402
import download as dl                                                        # noqa: E402
from test_ffmpeg_fetch import fake_spec, make_zip                            # noqa: E402

DISC = Path(os.environ.get('MA2_TEST_DISC', r'D:\ma2\disc\MechAssault 2.xiso'))
GB = 1024 ** 3
ODD = 'Spiele \u00dcn\u00ef \u03a9 \u65e5\u672c & 100%'                     # spaces, accents, Greek, Japanese, & and %


def win_error(code, filename=None):
    e = OSError(None, ctypes.FormatError(code).strip(), filename, code)
    return e


def lock(path, seconds):
    """Hold `path` open with no sharing for `seconds` (antivirus scanning it), in a thread. Returns the thread."""
    k = ctypes.windll.kernel32
    k.CreateFileW.restype = ctypes.c_void_p
    h = k.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x80, None)        # GENERIC_READ, no share, OPEN_EXISTING
    assert h not in (None, ctypes.c_void_p(-1).value), 'could not lock %s' % path
    t = threading.Thread(target=lambda: (time.sleep(seconds), k.CloseHandle(ctypes.c_void_p(h))), daemon=True); t.start()
    return t


class Base(unittest.TestCase):
    def setUp(self):
        (WORK / 'tmp').mkdir(exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix='ma2rob-124-', dir=str(WORK / 'tmp')))
        mock.patch.dict(os.environ, {'LOCALAPPDATA': str(self.tmp / 'appdata'), 'MA2_SHORTCUT_DIR': str(self.tmp / 'lnk')}).start()
        mock.patch.object(install, 'clean_stale_build_folders', lambda bases: []).start()
        self.logs = []

    def tearDown(self):
        mock.patch.stopall()
        for dirpath, dirs, files in os.walk(self.tmp):                       # (read-only leftovers of a failed test)
            for f in files:
                try: os.chmod(os.path.join(dirpath, f), stat.S_IWRITE)
                except OSError: pass
        shutil.rmtree(self.tmp, ignore_errors=True)

    def inst(self, dest=None, xiso=None):
        i = install.Installer(xiso, dest or self.tmp / 'Games' / precheck.FOLDER_NAME, log=self.logs.append)
        i.state = {'done': []}
        return i

    def long_dir(self, total):
        """A folder path of exactly `total` characters under self.tmp (made of 50-character pieces)."""
        p = str(self.tmp / 'L')
        while len(p) < total:                                                 # one short: lengthen the last piece
            left = total - len(p)                                             # (a separator plus a name needs 2)
            p += 'p' if left == 1 else '\\' + 'p' * min(49, left - 1)
        self.assertEqual(len(p), total)
        return Path(p)

    def errors(self, r):
        return {f.code for f in r.findings if f.level == 'error'}


# ---------------------------------------------------------------------------------------------------- paths
class Paths(Base):
    def test_spaces_and_non_ascii_install_folder_is_fine_and_builds_in_a_plain_folder(self):
        r = precheck.check_folder(str(self.tmp / ODD / precheck.FOLDER_NAME))
        self.assertEqual(self.errors(r), set())
        self.assertIn('tempbuild', {f.code for f in r.findings})                # the C++ build runs in C:\MA2RecompBuild-xxxx
        self.assertFalse(precheck.plain_path(str(self.tmp / ODD)))

    def test_folder_too_long_for_the_game_is_refused(self):
        with mock.patch.object(precheck, 'long_paths_enabled', lambda: True):
            ok, bad = self.long_dir(precheck.GAME_PATH_MAX), self.long_dir(precheck.GAME_PATH_MAX + 25)
            self.assertNotIn('toolong', self.errors(precheck.check_folder(str(ok))))
            r = precheck.check_folder(str(bad))
            self.assertIn('toolong', self.errors(r))
            msg = next(f.text for f in r.findings if f.code == 'toolong')
            self.assertEqual(msg, 'This folder path is too long (225 characters; at most 200). Choose a shorter one, e.g. '
                                  'C:\\Games\\MechAssault 2 Expanded.')

    def test_limit_counts_utf16_units(self):
        # Windows' path limit is in UTF-16 units: a Japanese character counts 1, an emoji (past U+FFFF) 2. 1.2.4 before this
        # counted Python characters, so a folder of emoji passed at up to twice the length Windows allows.
        self.assertEqual(precheck.path_units('C:\\Games'), 8)
        self.assertEqual(precheck.path_units('\u30b2\u30fc\u30e0'), 3)
        self.assertEqual(precheck.path_units('\U0001F3AE'), 2)
        with mock.patch.object(precheck, 'long_paths_enabled', lambda: True):
            base = str(self.tmp / 'U')
            pad = precheck.GAME_PATH_MAX - precheck.path_units(base) - 1          # room left under the limit, in units
            jp = Path(base + '\\' + '\u65e5' * pad)                            # exactly the limit in Japanese: fine
            self.assertEqual(precheck.path_units(str(jp)), precheck.GAME_PATH_MAX)
            self.assertNotIn('toolong', self.errors(precheck.check_folder(str(jp))))
            emoji = Path(base + '\\' + '\U0001F3AE' * (pad // 2 + 1))          # fewer characters than the limit, more units
            self.assertLessEqual(len(str(emoji)), precheck.GAME_PATH_MAX)
            r = precheck.check_folder(str(emoji))
            self.assertIn('toolong', self.errors(r))
            n = precheck.path_units(str(emoji))
            self.assertGreater(n, precheck.GAME_PATH_MAX)
            self.assertEqual(next(f.text for f in r.findings if f.code == 'toolong'), precheck.TOOLONG_TEXT % (n, precheck.GAME_PATH_MAX))
            disc = self.tmp / 'disc.xiso'; disc.write_bytes(b'x')
            with mock.patch.object(install, 'find_visual_studio', side_effect=AssertionError('not reached')):
                with self.assertRaises(install.Stop) as cm: self.inst(emoji, disc).check()   # the engine counts the same way
            self.assertEqual((cm.exception.kind, cm.exception.code), ('folder', 'toolong'))

    def test_without_long_paths_the_limit_is_lower(self):
        with mock.patch.object(precheck, 'long_paths_enabled', lambda: False):
            self.assertEqual(precheck.path_limit(), precheck.SHORT_PATH_MAX)
            self.assertNotIn('toolong', self.errors(precheck.check_folder(str(self.long_dir(150)))))
            self.assertIn('toolong', self.errors(precheck.check_folder(str(self.long_dir(170)))))
        # the limits leave room for the longest paths under the folder (see precheck.GAME_PATH_MAX)
        self.assertLess(precheck.SHORT_PATH_MAX + len('\\_work\\src\\game\\vendor\\ffmpeg-9.0.2-full_build-shared\\include\\'
                                                      'libavutil\\ambient_viewing_environment.h'), 260)
        self.assertLess(precheck.GAME_PATH_MAX + len('\\game_files\\Movie\\60\\Japanese\\ConquestIntro.bik'), 260)

    def test_engine_stops_on_a_too_long_folder_before_anything_is_made(self):
        disc = self.tmp / 'disc.xiso'; disc.write_bytes(b'x')
        i = self.inst(self.long_dir(230), disc)
        with mock.patch.object(precheck, 'long_paths_enabled', lambda: True), \
             mock.patch.object(install, 'find_visual_studio', side_effect=AssertionError('not reached')):
            with self.assertRaises(install.Stop) as cm: i.check()
        self.assertEqual((cm.exception.kind, cm.exception.code), ('folder', 'toolong'))
        self.assertEqual(str(cm.exception), precheck.TOOLONG_TEXT % (230, 200))

    def make_install(self, dest):
        for rel in ('MechAssault 2.exe', 'game_files/ma2.xbe', 'pc_assets/common.mgf'):
            (dest / rel).parent.mkdir(parents=True, exist_ok=True); (dest / rel).write_bytes(b'x')

    def test_an_install_already_in_a_too_long_folder_still_updates(self):
        # The refusal is for new installs: a pre-1.2.4 install in a longer folder (it may run: 200 is measured, 225 is not)
        # keeps its Update / Repair / Resume, in the window (the folder check before Install) and in the engine.
        dest = self.long_dir(precheck.GAME_PATH_MAX + 10)
        self.make_install(dest)
        with mock.patch.object(precheck, 'long_paths_enabled', lambda: True):
            self.assertNotIn('toolong', self.errors(precheck.check_folder(str(dest))))
            (dest / 'MechAssault 2.exe').unlink()                                   # an update stopped halfway: its state says so
            (dest / '_work').mkdir(); (dest / '_work' / 'state.json').write_text(json.dumps({'update': True, 'done': []}))
            self.assertNotIn('toolong', self.errors(precheck.check_folder(str(dest))))
            (dest / '_work' / 'state.json').write_text(json.dumps({'done': []}))    # a new install stopped halfway: refused
            self.assertIn('toolong', self.errors(precheck.check_folder(str(dest))))
            disc = self.tmp / 'disc.xiso'; disc.write_bytes(b'x')
            i = self.inst(dest, disc); i.state = {'update': True, 'done': []}
            with mock.patch.object(install, 'find_visual_studio', side_effect=install.Stop('past the folder check', 'compiler')):
                with self.assertRaises(install.Stop) as cm: i.check()
            self.assertEqual(str(cm.exception), 'past the folder check')

    def seed_folder(self, dest):
        """The folder the shader step hands to shader_seed.make_seed for this install folder (make_seed itself stubbed)."""
        seen = []
        def make_seed(d, work, kernel, **kw):
            seen.append(Path(work)); self.assertTrue(Path(work).is_dir()); return {'ok': False, 'why': 'test'}
        i = install.Installer(None, dest, log=self.logs.append, shaders=True)
        i.state = {'done': []}
        with mock.patch.object(shader_seed, 'make_seed', make_seed), mock.patch.object(i, 'seed_aside', lambda: None):
            i.shader_seed()
        self.assertFalse(seen[0].exists())                                 # removed afterwards either way
        return seen[0]

    def test_shader_search_folder_fits_the_game(self):
        """1.2.3: an install folder over ~155 characters gave the game a harvest folder past its limit (179); the search
        then found nothing ('0 found in 13 level(s)', measured on a 190-character install). Now it searches in a short folder."""
        short = self.tmp / 'Games' / precheck.FOLDER_NAME
        self.assertEqual(self.seed_folder(short), short / '_work' / 'shader-seed')
        w = self.seed_folder(self.long_dir(190))
        self.assertTrue(w.name.startswith('MA2Seed-'), w)
        self.assertLessEqual(len(str(w / 'localappdata')), install.SEED_DIR_MAX)
        self.assertTrue(any('the search runs in' in l for l in self.logs), self.logs)

    def test_disc_folder_with_spaces_non_ascii_and_over_260_characters_is_copied(self):
        src = self.long_dir(250) / ODD / 'Disc Dump'
        (src / 'Movie' / '60').mkdir(parents=True)
        (src / 'ma2.xbe').write_bytes(b'xbe'); (src / 'Movie' / '60' / 'MAIntro.bik').write_bytes(b'bik' * 100)
        self.assertGreater(len(str(src / 'Movie' / '60' / 'MAIntro.bik')), 260)
        if not precheck.long_paths_enabled(): self.skipTest('Windows long paths are off on this PC')
        dst = self.tmp / ODD / 'game_files'
        self.inst().copy_folder(src, dst)
        self.assertEqual((dst / 'Movie' / '60' / 'MAIntro.bik').read_bytes(), b'bik' * 100)


class WindowNotice(Base):
    """The window's Setup screen: a too-long folder shows the notice and INSTALL is not offered (transparent off-screen window)."""
    def test_setup_shows_the_too_long_notice(self):
        import rig
        from rig import pump, until
        root, app = rig.make(scale=1.0); pump(root, 0.4)
        self.addCleanup(lambda: app.close())
        dest = self.long_dir(precheck.GAME_PATH_MAX + 20)
        with mock.patch.object(precheck, 'long_paths_enabled', lambda: True):
            app.set_dest(str(dest)); self.assertTrue(until(root, lambda: app.folder is not None, 20))
            app.disc = str(self.tmp / 'disc.xiso'); app.image = precheck.ImageResult(True, 'ok', '', '', {})
            app.facts['compiler'] = {'state': 'ready'}; app.facts['sac'] = None
            app.render(); pump(root, 0.3)
        self.assertEqual(app.folder.first_error().code, 'toolong')
        cv = app.cv
        text = ' | '.join(cv.itemcget(i, 'text') for i in cv.find_withtag('s') if cv.type(i) == 'text')
        self.assertIn(precheck.TOOLONG_TEXT % (220, 200), text)
        self.assertFalse(app.primary.text == 'INSTALL' and app.primary.enabled)


# ---------------------------------------------------------------------------------------------------- locale
class Locale(unittest.TestCase):
    def setUp(self):
        self.saved = locale.setlocale(locale.LC_ALL)
        try:
            locale.setlocale(locale.LC_ALL, 'de-DE')
        except locale.Error:
            self.skipTest('no German locale')

    def tearDown(self):
        locale.setlocale(locale.LC_ALL, self.saved)

    def test_decimal_comma_locale_keeps_numbers_and_kinds(self):
        self.assertEqual(locale.localeconv()['decimal_point'], ',')
        self.assertIn('1.5 GB', 'Not enough space: needs %.1f GB' % 1.5)        # the installer's own texts and logs
        self.assertEqual(precheck.build_jobs(4, 5.5 * GB, 7.8 * GB), 2)

    def test_german_tool_output_is_classified_by_its_codes(self):
        C = install.classify
        self.assertEqual(C(['OSError: [WinError 112] Auf dem Datentr\u00e4ger ist nicht genug Speicherplatz vorhanden'], 'unpack'), 'disk_full')
        self.assertEqual(C(['PermissionError: [WinError 5] Zugriff verweigert'], 'unpack'), 'access_denied')
        self.assertEqual(C(['LINK : fatal error LNK1102: Nicht genügend Arbeitsspeicher'], 'CMake + Ninja'), 'out_of_memory')

    def test_disk_full_compiler_and_linker_codes(self):
        """1.2.3: these read as compile_error ("The C++ tools reported an error") on every non-English Visual Studio."""
        C = install.classify
        t = 'CMake + Ninja (the C++ build)'
        self.assertEqual(C(['x.c(1): fatal error C1085: Kompilergenerierte Datei kann nicht geschrieben werden', 'FAILED: a.obj'], t), 'disk_full')
        self.assertEqual(C(['LINK : fatal error LNK1180: Nicht genügend Speicherplatz für den Linkvorgang'], t), 'disk_full')
        self.assertEqual(C(['LINK : fatal error LNK1201: Fehler beim Schreiben in die Programmdatenbank'], t), 'disk_full')
        self.assertEqual(C(['x.c(1): fatal error C1083: Datei kann nicht geöffnet werden', 'FAILED: a.obj'], t), 'compile_error')

    def test_disk_full_build_is_not_retried_as_a_path_error(self):
        src = (REPO / 'kit' / 'installer' / 'install.py').read_text(encoding='utf-8')
        self.assertIn("and e.kind != 'disk_full' and path_error(getattr(e, 'tail', []))", src)


# ---------------------------------------------------------------------------------------------------- OneDrive
class OneDrive(Base):
    def test_documents_in_onedrive(self):
        docs = self.tmp / 'Users' / 'P' / 'OneDrive - Contoso' / 'Dokumente'
        with mock.patch.dict(os.environ, {'MA2_DOCUMENTS_DIR': str(docs), 'OneDrive': str(self.tmp / 'Users' / 'P' / 'OneDrive - Contoso')}):
            self.assertEqual(install.scenarios_dir(), docs / 'MechAssault 2' / 'Scenarios')
            r = precheck.check_folder(str(docs / precheck.FOLDER_NAME))
            self.assertIn('onedrive', {f.code for f in r.findings})
            self.assertEqual(self.errors(r), set())                             # a warning, the install still works

    def test_real_documents_folder_is_the_one_the_game_uses(self):
        os.environ.pop('MA2_DOCUMENTS_DIR', None)
        d = install.documents_dir()                    # SHGetKnownFolderPath(FOLDERID_Documents): follows a OneDrive move,
        self.assertTrue(d.is_absolute())               # as the game's ma2_scenario.c does
        game = (REPO / 'kit' / 'source' / 'game' / 'src' / 'scenario' / 'ma2_scenario.c').read_text(encoding='utf-8')
        self.assertIn('SHGetKnownFolderPath(&FOLDERID_Documents', game)


# ---------------------------------------------------------------------------------------------------- disk full
class DiskFull(Base):
    def dump(self):
        src = self.tmp / 'dump'; (src / 'Levels').mkdir(parents=True)
        (src / 'ma2.xbe').write_bytes(b'xbe'); (src / 'Levels' / 'a.wdf').write_bytes(b'w' * 10)
        return src

    def test_disc_folder_copy_on_a_full_drive_is_disk_full_not_disc(self):
        real = shutil.copyfile
        def full(a, b, *k, **kw):
            if Path(a).name == 'a.wdf': raise win_error(112)
            return real(a, b, *k, **kw)
        with mock.patch.object(install.shutil, 'copyfile', full):
            with self.assertRaises(install.Stop) as cm: self.inst().copy_folder(self.dump(), self.tmp / 'game_files')
        self.assertEqual(cm.exception.kind, 'disk_full')
        self.assertTrue(str(cm.exception).startswith('The drive ran out of space during "Extracting game files" ('))
        self.assertNotIn('complete copy of the disc', str(cm.exception))

    def test_disc_folder_copy_blocked_on_the_install_side_is_access_denied(self):
        real = shutil.copyfile
        def blocked(a, b, *k, **kw):
            if Path(a).name == 'a.wdf': raise PermissionError(errno.EACCES, 'Access is denied', str(b), 5)
            return real(a, b, *k, **kw)
        with mock.patch.object(install.shutil, 'copyfile', blocked):
            with self.assertRaises(install.Stop) as cm: self.inst().copy_folder(self.dump(), self.tmp / 'game_files')
        self.assertEqual(cm.exception.kind, 'access_denied')

    def test_unreadable_disc_folder_is_still_a_disc_problem(self):
        real = shutil.copyfile
        def unreadable(a, b, *k, **kw):
            if Path(a).name == 'a.wdf': raise OSError(errno.EIO, 'The request could not be performed because of an I/O device error', str(a), 1117)
            return real(a, b, *k, **kw)
        with mock.patch.object(install.shutil, 'copyfile', unreadable):
            with self.assertRaises(install.Stop) as cm: self.inst().copy_folder(self.dump(), self.tmp / 'game_files')
        self.assertEqual(cm.exception.kind, 'disc')
        self.assertIn('Is it a complete copy of the disc?', str(cm.exception))

    def run_one_step(self, exc):
        i = self.inst()
        def step(): raise exc
        with mock.patch.object(i, 'steps', lambda: [('analyze', 'Analysing the game program', step)]):
            i.work.mkdir(parents=True, exist_ok=True)
            with self.assertRaises(BaseException) as cm: i.run_steps()
        return cm.exception

    def test_a_full_drive_in_any_step_is_disk_full(self):
        e = self.run_one_step(win_error(112))
        self.assertIsInstance(e, install.Stop)
        self.assertEqual(e.kind, 'disk_full')
        self.assertTrue(str(e).startswith('The drive ran out of space during "Analysing the game program" ('))
        e = self.run_one_step(OSError(errno.ENOSPC, 'No space left on device'))
        self.assertEqual(getattr(e, 'kind', None), 'disk_full')

    def test_other_os_errors_are_unchanged(self):
        e = self.run_one_step(FileNotFoundError(errno.ENOENT, 'gone', 'x'))
        self.assertIsInstance(e, FileNotFoundError)                          # as in 1.2.3: Something went wrong + the traceback


# ---------------------------------------------------------------------------------------------------- Visual Studio parts
class VisualStudioParts(Base):
    def fake_vs(self, cmake=True):
        vs = self.tmp / 'VS'
        (vs / 'VC/Auxiliary/Build').mkdir(parents=True, exist_ok=True); (vs / 'VC/Auxiliary/Build/vcvars64.bat').write_text('@echo off')
        (vs / 'VC/Tools/MSVC/14.44.0/bin/Hostx64/x64').mkdir(parents=True, exist_ok=True); (vs / 'VC/Tools/MSVC/14.44.0/bin/Hostx64/x64/cl.exe').write_bytes(b'')
        if cmake:
            c = vs / 'Common7/IDE/CommonExtensions/Microsoft/CMake'
            (c / 'CMake/bin').mkdir(parents=True); (c / 'CMake/bin/cmake.exe').write_bytes(b'')
            (c / 'Ninja').mkdir(parents=True); (c / 'Ninja/ninja.exe').write_bytes(b'')
        return vs

    def find(self, vs, sdk=True):
        with mock.patch.object(install.wine_host, 'use_clang', lambda: False), \
             mock.patch.object(install, 'vs_instances', lambda: [{'installationPath': str(vs), 'installationVersion': '17.14'}]), \
             mock.patch.object(install, 'windows_sdk', lambda: Path('windows.h') if sdk else None):
            return install.find_visual_studio()

    def test_complete(self):
        self.assertEqual(self.find(self.fake_vs())[3], self.tmp / 'VS')

    def test_without_cmake_tools(self):
        with self.assertRaises(install.Stop) as cm: self.find(self.fake_vs(cmake=False))
        self.assertEqual((cm.exception.kind, cm.exception.missing), ('compiler', ['cmake']))
        self.assertIn('C++ CMake tools for Windows', str(cm.exception))

    def test_without_windows_sdk(self):
        with self.assertRaises(install.Stop) as cm: self.find(self.fake_vs(), sdk=False)
        self.assertEqual(cm.exception.missing, ['sdk'])
        self.assertIn('Windows', str(cm.exception))

    def test_missing_cmake_is_added_through_the_visual_studio_installer(self):
        vs = self.fake_vs(cmake=False)
        disc = self.tmp / 'disc.xiso'; disc.write_bytes(b'x')
        i = self.inst(xiso=disc)
        calls = []
        def add(v, miss, log, cancelled):
            calls.append(miss); self.fake_vs(cmake=True); return ''
        with mock.patch.object(install.wine_host, 'use_clang', lambda: False), \
             mock.patch.object(install, 'vs_instances', lambda: [{'installationPath': str(vs)}]), \
             mock.patch.object(install, 'windows_sdk', lambda: Path('windows.h')), \
             mock.patch.object(install, 'add_vs_parts', add), \
             mock.patch.object(install.Installer, 'plan_reuse', lambda self: None), \
             mock.patch.object(install.Installer, 'remember_install', lambda self, **k: None):
            try: i.check()
            except install.Stop as e:
                if e.kind == 'compiler': raise
        self.assertEqual(calls, [['cmake']])


# ---------------------------------------------------------------------------------------------------- FFmpeg
class CutOff(http.server.BaseHTTPRequestHandler):
    """Serves one file; the first request stops halfway (the connection drops), later ones send it whole."""
    data, hits = b'', []
    def log_message(self, *a): pass
    def do_GET(self):
        CutOff.hits.append(self.headers.get('Range'))
        self.send_response(200); self.send_header('Content-Length', str(len(self.data))); self.end_headers()
        if len(CutOff.hits) == 1:
            self.wfile.write(self.data[:len(self.data) // 2]); self.wfile.flush(); self.close_connection = True
            self.connection.shutdown(2)
        else:
            self.wfile.write(self.data)


class FFmpeg(Base):
    def setUp(self):
        super().setUp()
        self.saved = ffmpeg_fetch.SPEC
        ffmpeg_fetch.SPEC = fake_spec()
        ffmpeg_fetch.SPEC['urls'] = ['https://127.0.0.1:9/' + ffmpeg_fetch.SPEC['archive']]     # nothing listens there: offline
        os.environ.pop('MA2_FFMPEG_SOURCE', None)
        self.target = self.tmp / 'work' / 'deps' / ffmpeg_fetch.NAME

    def tearDown(self):
        ffmpeg_fetch.SPEC = self.saved
        super().tearDown()

    def test_a_download_cut_off_partway_is_fetched_again(self):
        z = make_zip(self.tmp / 'ff.zip', files={k: v * 4000 for k, v in __import__('test_ffmpeg_fetch').FILES.items()})
        ffmpeg_fetch.SPEC['files'] = {k: __import__('hashlib').sha256(v * 4000).hexdigest() for k, v in __import__('test_ffmpeg_fetch').FILES.items()}
        ffmpeg_fetch.SPEC['sizes'] = {k: len(v) * 4000 for k, v in __import__('test_ffmpeg_fetch').FILES.items()}
        CutOff.data, CutOff.hits = z.read_bytes(), []
        srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), CutOff)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            ffmpeg_fetch.SPEC['urls'] = ['http://127.0.0.1:%d/%s' % (srv.server_address[1], ffmpeg_fetch.SPEC['archive'])]
            with mock.patch.object(dl, 'time', mock.Mock(sleep=lambda s: None, monotonic=time.monotonic, time=time.time)):
                self.assertEqual(ffmpeg_fetch.ensure(self.target, self.logs.append), self.target)
        finally:
            srv.shutdown(); srv.server_close()
        self.assertEqual(ffmpeg_fetch.verify(self.target), [])
        self.assertGreaterEqual(len(CutOff.hits), 2)

    def test_offline_with_the_work_folder_copy(self):
        os.environ['MA2_FFMPEG_SOURCE'] = str(make_zip(self.tmp / 'x.zip')); ffmpeg_fetch.ensure(self.target, self.logs.append)
        del os.environ['MA2_FFMPEG_SOURCE']
        self.assertEqual(ffmpeg_fetch.ensure(self.target, self.logs.append), self.target)

    def test_offline_with_the_download_cache_of_an_earlier_install(self):
        cache = dl.cache_dir(); cache.mkdir(parents=True)
        make_zip(cache / dl._cache_name(ffmpeg_fetch.cache_key()))
        self.assertEqual(ffmpeg_fetch.ensure(self.target, self.logs.append), self.target)
        self.assertTrue(any('download cache' in l for l in self.logs), self.logs)

    def test_offline_with_the_zip_in_the_install_folder(self):
        dest = self.tmp / 'dest'; dest.mkdir()
        make_zip(dest / ffmpeg_fetch.SPEC['archive'])
        self.assertEqual(ffmpeg_fetch.ensure(self.target, self.logs.append, look_in=[dest]), self.target)

    def test_a_cut_off_zip_in_the_install_folder_offline_says_what_to_do(self):
        dest = self.tmp / 'dest'; dest.mkdir()
        z = make_zip(dest / ffmpeg_fetch.SPEC['archive'])
        z.write_bytes(z.read_bytes()[:len(z.read_bytes()) // 2])
        with self.assertRaises(ffmpeg_fetch.FetchError) as cm:
            ffmpeg_fetch.ensure(self.target, self.logs.append, look_in=[dest])
        self.assertIn('Without internet on this PC', str(cm.exception))
        self.assertFalse(self.target.exists())


# ---------------------------------------------------------------------------------------------------- read-only / locked
class Locked(Base):
    def tree(self):
        t = self.tmp / 'game_files'; (t / 'Levels').mkdir(parents=True)
        for n in ('a.wdf', 'b.wdf'): (t / 'Levels' / n).write_bytes(b'x')
        os.chmod(t / 'Levels' / 'a.wdf', stat.S_IREAD)
        return t

    def test_plain_rmtree_stops_on_a_read_only_file(self):           # what 1.2.3's steps did
        with self.assertRaises(PermissionError): shutil.rmtree(self.tree())

    def test_clear_owned_removes_read_only_files(self):
        t = self.tree(); install.clear_owned(t, self.logs.append)
        self.assertFalse(t.exists())

    def test_clear_owned_waits_for_a_file_held_for_a_moment(self):
        t = self.tree(); th = lock(t / 'Levels' / 'b.wdf', 1.0)
        install.clear_owned(t, self.logs.append); th.join()
        self.assertFalse(t.exists())
        self.assertTrue(any('the file is busy' in l for l in self.logs), self.logs)

    def test_extract_over_a_read_only_game_files_folder(self):
        """Re-running an install whose game_files has read-only files (the disc folder chosen again)."""
        dest = self.tmp / 'Games' / precheck.FOLDER_NAME
        out = dest / 'game_files'; (out / 'Levels').mkdir(parents=True)
        (out / 'Levels' / 'old.wdf').write_bytes(b'x'); os.chmod(out / 'Levels' / 'old.wdf', stat.S_IREAD)
        src = self.tmp / 'dump'; src.mkdir(); (src / 'ma2.xbe').write_bytes(b'xbe')
        i = self.inst(dest, src)
        with mock.patch.object(i, 'ensure_toolkit', lambda: None), mock.patch.object(i, 'verify_disc_files', lambda: None), \
             mock.patch.object(install, 'sha256', lambda p: install.RELEASE['xbe_sha256']):
            i.extract()
        self.assertTrue((out / 'ma2.xbe').is_file()); self.assertFalse((out / 'Levels').exists())

    def test_state_json_held_by_antivirus_is_waited_for(self):
        i = self.inst(); i.work.mkdir(parents=True); i.save()
        th = lock(i.work / 'state.json', 1.0)
        i.state['done'] = ['check']; i.save(); th.join()
        self.assertEqual(json.loads((i.work / 'state.json').read_text(encoding='utf-8'))['done'], ['check'])

    def test_a_blocked_file_in_a_step_is_access_denied(self):
        for code, words in ((32, 'blocked x.obj during'), (225, 'virus')):
            i = self.inst(); i.work.mkdir(parents=True, exist_ok=True)
            def step(): raise win_error(code, str(self.tmp / 'x.obj'))
            with mock.patch.object(i, 'steps', lambda: [('build', 'Compiling the game', step)]):
                with self.assertRaises(install.Stop) as cm: i.run_steps()
            self.assertEqual(cm.exception.kind, 'access_denied'); self.assertIn(words, str(cm.exception))


# ---------------------------------------------------------------------------------------------------- 4 cores, 8 GB
class SmallPC(unittest.TestCase):
    def test_four_cores_eight_gb(self):
        self.assertEqual(precheck.build_jobs(4, 5.5 * GB, 7.8 * GB), 2)
        self.assertEqual(precheck.build_jobs(4, 2.0 * GB, 7.8 * GB), 1)           # little free: one compile
        self.assertEqual(shader_seed.workers_for(4), 3)
        self.assertLessEqual(precheck.estimate_minutes(4, 5.5 * GB, 7.8 * GB), 60)


# ---------------------------------------------------------------------------------------------------- re-run over a half-finished install
class Rerun(Base):
    def resume(self, text, steps_seen):
        dest = self.tmp / 'Games' / precheck.FOLDER_NAME
        (dest / '_work').mkdir(parents=True); (dest / '_work' / 'state.json').write_text(text, encoding='utf-8')
        i = install.Installer(None, dest, log=self.logs.append, keep_awake=False)
        def steps():
            return [('check', 'Checking requirements', lambda: steps_seen.append('check')),
                    ('analyze', 'Analysing the game program', lambda: steps_seen.append('analyze'))]
        with mock.patch.object(i, 'steps', steps), mock.patch.object(i, 'remember_install', lambda **k: None), \
             mock.patch.object(i, 'prune_previous', lambda: None):
            i.until = 'analyze'
            i.run()
        return i

    def test_damaged_but_valid_json_starts_the_steps_again(self):
        for text in ('[]', 'null', '{}', '{"done": "check"}'):
            seen = []
            i = self.resume(text, seen)
            self.assertEqual(seen, ['check', 'analyze'], text)
            self.assertEqual(i.state['done'], ['analyze'], text)
            shutil.rmtree(self.tmp / 'Games')

    def test_unreadable_state_starts_the_steps_again(self):
        for text in ('', '\0' * 64, '{"done": ["check"'):
            seen = []
            self.resume(text, seen)
            self.assertEqual(seen, ['check', 'analyze'], repr(text))
            shutil.rmtree(self.tmp / 'Games')

    def test_damaged_record_still_offers_resume(self):
        # rel-124 (review #14): the window and the engine agree. A state.json that parses but is not an object is an
        # unfinished install (Resume, which then starts the steps again), not a folder of other files.
        for text in ('[]', 'null', '"x"', '7'):
            dest = self.tmp / 'Games' / precheck.FOLDER_NAME
            (dest / '_work').mkdir(parents=True); (dest / '_work' / 'state.json').write_text(text, encoding='utf-8')
            self.assertEqual(precheck.read_state(dest), {'done': []}, text)
            self.assertEqual(install.launcher_plan(dest), 'resume', text)
            shutil.rmtree(self.tmp / 'Games')

    def test_finished_steps_are_kept(self):
        seen = []
        self.resume(json.dumps({'done': ['analyze'], 'kit_id': install.KIT_ID, 'release': install.RELEASE['release_executable_sha256']}), seen)
        self.assertEqual(seen, ['check'])


# ---------------------------------------------------------------------------------------------------- disc: odd case
class DiscCase(Base):
    def test_folder_dump_with_upper_case_names(self):
        if not DISC.is_file(): self.skipTest('the disc image is not at hand')
        sys.path.insert(0, str(REPO / 'kit' / 'toolkit'))
        from tools.xiso import xdvdfs
        dump = self.tmp / 'MA2 DUMP'; dump.mkdir()
        with xdvdfs.Xiso(str(DISC)) as img:
            data = img.read(img.find('ma2.xbe'))
        (dump / 'MA2.XBE').write_bytes(data)
        self.assertTrue(precheck.validate_image(dump, install.RELEASE).ok)
        i = self.inst(xiso=dump / 'MA2.XBE')
        self.assertEqual(i.xiso, dump.resolve())                             # the xbe itself names its folder, any case

    def test_image_with_odd_case_extension(self):
        if not DISC.is_file(): self.skipTest('the disc image is not at hand')
        if Path(DISC).drive.lower() != Path(self.tmp).drive.lower(): self.skipTest('the disc is on another drive')
        odd = self.tmp / 'mECHaSSAULT 2.XiSo'
        os.link(DISC, odd)                                                   # a hard link: nothing is copied
        try:
            r = precheck.validate_image(odd, install.RELEASE)
            self.assertTrue(r.ok, r.message)
        finally:
            odd.unlink()


if __name__ == '__main__':
    unittest.main(verbosity=2)
