"""1.2.4, second pass: the installer under conditions players hit. Every engine test runs the real Installer.run() (state.json,
resume, the update's .previous files and rollback, finish, stamp, manifest, _previous); only the long steps are faked. No disc,
no real install: everything is under tests/tmp. Each test says what 1.2.3 did when it differs.

  Cancel       Cancel at the end of every step (the step's work done, not yet marked), then Try again: a new install leaves no
               trace when nothing was finished and resumes otherwise; an update puts the old game back every time, then finishes.
  Disk full    NEW: the drive filling when a step is marked done, or before the first step, is disk_full (1.2.3: a raw OSError,
               "Something went wrong"); an update still gets its old game back (the record that could not be saved is not left
               asking for it again); a cut-off MechAssault 2.exe.new is removed.
  Two at once  NEW: a second installer on the same folder (another process, another Windows user, or an engine whose exe was
               ended in Task Manager) stops with kind 'busy' before it reads or writes anything (1.2.3: both ran on one _work
               folder); Uninstall and Rollback wait their turn too; another folder is not blocked.
  Locked       an update while MechAssault 2.exe is held open stops as access_denied with the old game as it was, and Try
               again finishes; a folder without write access is refused; NEW: a folder this account may not even list is
               'readonly' in the window's check (1.2.3: PermissionError out of check_folder).
  Damaged      NEW: an install whose MechAssault 2.exe (antivirus) or pc_assets is gone is repaired (1.2.3: the window called
               it "not empty", --update said there was no install to update) and can be uninstalled; a truncated exe is
               replaced.
  TEMP         NEW: TEMP/TMP naming a folder that is gone (deleted, or on a drive that is not there) is made again or replaced
               by %LOCALAPPDATA%\\Temp for the run and its tools; with the real compiler when Visual Studio is on this PC (1.2.3:
               C1083 "Cannot open compiler intermediate file", then a pointless retry in a plain folder). The installer exe
               unpacks to %LOCALAPPDATA%\\Temp then (1.2.3: "Cannot write to the temporary folder ... antivirus").
  Code page    NEW: tool output this code page cannot decode (vswhere, tasklist, nvidia-smi) no longer stops the Systems check or
               makes the Visual Studio Installer look finished.
  Network      the self-update download cut off halfway (connection reset) fails cleanly: its folder is deleted, the install
               is untouched.
  Paths        the whole engine run (Cancel, retry, finish) in a folder with spaces, non-ASCII and a long path.

    py -3.13 -B -m unittest test_robust_2        (from tests/installer)
"""
import ctypes, json, os, shutil, stat, string, subprocess, sys, tempfile, threading, time, unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
REPO = HERE.parents[1]
WORK = HERE.parent
sys.path.insert(0, str(REPO / 'kit' / 'installer'))
import precheck, install, selfupdate                                         # noqa: E402

STUB = REPO / 'installer-exe' / 'stub.exe'
ODD = 'Spiele \u00dcn\u00ef \u03a9 \u65e5\u672c & 100%'
NEW_STEPS = ['check', 'disc', 'extract', 'analyze', 'recompile', 'generate', 'patch', 'build', 'assets', 'install']
UPDATE_STEPS = ['check', 'verify', 'analyze', 'recompile', 'generate', 'patch', 'build', 'assets', 'install']
NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def win_error(code, filename=None):
    return OSError(None, ctypes.FormatError(code).strip(), filename, code)


def missing_drive():
    """A drive letter with nothing behind it (a RAM disk or USB stick that is gone)."""
    used = ctypes.windll.kernel32.GetLogicalDrives()
    for i, letter in reversed(list(enumerate(string.ascii_uppercase))):
        if i > 3 and not used & (1 << i): return letter + ':'
    raise unittest.SkipTest('every drive letter is in use')


class Base(unittest.TestCase):
    def setUp(self):
        (WORK / 'tmp').mkdir(exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix='ma2rob2-', dir=str(WORK / 'tmp')))
        self.env = {'LOCALAPPDATA': str(self.tmp / 'appdata'), 'MA2_SHORTCUT_DIR': str(self.tmp / 'lnk'),
                    'TEMP': str(self.tmp / 'temp'), 'TMP': str(self.tmp / 'temp')}
        (self.tmp / 'temp').mkdir()
        mock.patch.dict(os.environ, self.env).start()
        mock.patch.object(install, 'clean_stale_build_folders', lambda bases: []).start()
        mock.patch.object(install, 'clear_resume_after_restart', lambda: False).start()      # (never the real RunOnce key)
        mock.patch.object(install.Installer, 'game_files_ok', lambda self: (self.dest / 'game_files' / 'ma2.xbe').is_file()).start()
        self.logs, self.ran = [], []

    def tearDown(self):
        mock.patch.stopall()
        tempfile.tempdir = None
        for dirpath, dirs, files in os.walk(self.tmp):
            for f in files:
                try: os.chmod(os.path.join(dirpath, f), stat.S_IWRITE)
                except OSError: pass
        shutil.rmtree(self.tmp, ignore_errors=True)

    # -- a fake install: every step records itself; the steps that change the install folder do what the real ones do to it
    def engine(self, dest, update=False, fault=None, after=None, block=None):
        """An Installer with the long steps faked. fault=(step, fn(inst)) runs at the end of that step (its work done, not yet
        marked done); block=(step, threading.Event) waits there."""
        inst = install.Installer(None, dest, update=update, log=self.logs.append, keep_awake=False)
        test = self

        def step(name, body=None):
            def run():
                test.ran.append(name)
                if body: body()
                if block and block[0] == name: block[1].wait(30)
                if fault and fault[0] == name: fault[1](inst)
            return run

        def extract():
            (inst.dest / 'game_files').mkdir(parents=True, exist_ok=True); (inst.dest / 'game_files' / 'ma2.xbe').write_bytes(b'xbe')

        def assets():
            inst.keep_previous(inst.dest / 'pc_assets')
            (inst.dest / 'pc_assets').mkdir(exist_ok=True); (inst.dest / 'pc_assets' / 'common.mgf').write_text('new-mgf')

        def install_files():
            exe = inst.dest / 'MechAssault 2.exe'
            inst.keep_previous(exe); exe.write_text('new-exe')

        inst.build_root = lambda: inst.work        # (never a C:\MA2RecompBuild-xxxx folder for a test)
        def build():
            b = inst.build_root() / 'build'; b.mkdir(parents=True, exist_ok=True); (b / 'mechassault2_recomp.exe').write_text('new-exe')

        for name in ('check', 'disc', 'verify', 'analyze', 'recompile', 'generate', 'patch'):
            setattr(inst, name, step(name))
        inst.extract = step('extract', extract)
        inst.build_step = step('build', build)
        inst.assets = step('assets', assets)
        inst.install = step('install', install_files)
        return inst

    def old_install(self, dest, kit='oldkit'):
        """A finished 1.2.3 install (the files is_install looks for, its stamp)."""
        for f, t in (('MechAssault 2.exe', 'old-exe'), ('game_files/ma2.xbe', 'xbe'), ('pc_assets/common.mgf', 'old-mgf'),
                     ('avcodec-63.dll', 'dll')):
            (dest / f).parent.mkdir(parents=True, exist_ok=True); (dest / f).write_text(t)
        (dest / precheck.STAMP).write_text(json.dumps({'kit_id': kit, 'version': '2026.12.01', 'public_version': '1.2.3'}))
        return dest

    def cancel(self, inst):
        inst.cancel(); raise install.Stop('Cancelled.', 'cancelled')

    def run_engine(self, inst):
        try:
            inst.run(); return None
        except install.Stop as e:
            return e

    def assert_finished(self, d, exe='new-exe'):
        self.assertTrue(precheck.is_install(d))
        self.assertEqual((d / 'MechAssault 2.exe').read_text(), exe)
        self.assertEqual(precheck.read_stamp(d)['kit_id'], install.KIT_ID)
        self.assertIsNone(precheck.read_state(d), 'a finished install leaves no state.json')
        self.assertEqual(list(d.rglob('*.previous')), [])
        self.assertFalse((d / 'MechAssault 2.exe.new').exists())


# ---------------------------------------------------------------------------------------------------- cancel at every step
class Cancel(Base):
    def test_new_install_cancel_at_every_step_then_try_again(self):
        for at in NEW_STEPS:
            with self.subTest(step=at):
                d = self.tmp / ('new-' + at) / precheck.FOLDER_NAME
                e = self.run_engine(self.engine(d, fault=(at, self.cancel)))
                self.assertEqual(getattr(e, 'kind', None), 'cancelled')
                before = NEW_STEPS[1:NEW_STEPS.index(at)]                     # ('check' is never marked done)
                if not before:
                    self.assertFalse(d.exists(), 'nothing finished: no trace in the install folder')
                else:
                    self.assertEqual(precheck.read_state(d)['done'], before)
                    self.assertNotIn('in_progress', precheck.read_state(d), 'a Cancel is not a power loss')
                self.ran.clear()
                self.assertIsNone(self.run_engine(self.engine(d)))
                self.assertEqual(self.ran, ['check'] + [s for s in NEW_STEPS[1:] if s not in before])
                self.assert_finished(d)

    def test_update_cancel_at_every_step_keeps_the_old_game_then_try_again(self):
        for at in UPDATE_STEPS:
            with self.subTest(step=at):
                d = self.old_install(self.tmp / ('upd-' + at))
                e = self.run_engine(self.engine(d, update=True, fault=(at, self.cancel)))
                self.assertEqual(getattr(e, 'kind', None), 'cancelled')
                self.assertEqual((d / 'MechAssault 2.exe').read_text(), 'old-exe', 'the old game is back')
                self.assertEqual((d / 'pc_assets' / 'common.mgf').read_text(), 'old-mgf')
                self.assertEqual(precheck.read_stamp(d)['kit_id'], 'oldkit')
                self.assertEqual(list(d.rglob('*.previous')), [])
                self.assertTrue(precheck.is_install(d), 'still playable')
                self.ran.clear()
                self.assertIsNone(self.run_engine(self.engine(d, update=True)))
                self.assert_finished(d)
                self.assertEqual(install.read_previous(d)['version'], '1.2.3')
                self.assertEqual((d / '_previous' / 'files' / 'MechAssault 2.exe').read_text(), 'old-exe')

    def test_cancel_twice_in_a_row_then_finish(self):
        d = self.old_install(self.tmp / 'twice')
        for at in ('patch', 'install'):
            self.assertEqual(self.run_engine(self.engine(d, update=True, fault=(at, self.cancel))).kind, 'cancelled')
            self.assertEqual((d / 'MechAssault 2.exe').read_text(), 'old-exe')
        self.assertIsNone(self.run_engine(self.engine(d, update=True)))
        self.assert_finished(d)

    def test_odd_and_long_folder_cancel_then_finish(self):
        base = self.tmp / ODD
        p = str(base)
        while len(p) < 150: p += '\\' + 'Ordner \u00e4\u00f6\u00fc ' + 'x' * 10
        d = Path(p) / precheck.FOLDER_NAME
        self.assertEqual(self.run_engine(self.engine(d, fault=('build', self.cancel))).kind, 'cancelled')
        self.assertIsNone(self.run_engine(self.engine(d)))
        self.assert_finished(d)


# ---------------------------------------------------------------------------------------------------- disk full
class DiskFull(Base):
    def full_state(self):
        """write_whole fails with ERROR_DISK_FULL for state.json while full['on'] is set (the drive filled up)."""
        full = {'on': False}
        real = install.write_whole
        def write_whole(path, data, encoding='utf-8'):
            if full['on'] and Path(path).name == 'state.json': raise win_error(112, str(path))
            return real(path, data, encoding)
        mock.patch.object(install, 'write_whole', write_whole).start()
        return full

    def test_drive_fills_when_a_step_is_marked_done(self):
        # 1.2.3: OSError [WinError 112] from done() -> "Something went wrong"
        full = self.full_state()
        d = self.tmp / 'new' / precheck.FOLDER_NAME
        e = self.run_engine(self.engine(d, fault=('patch', lambda inst: full.update(on=True))))
        self.assertEqual(getattr(e, 'kind', None), 'disk_full', e)
        self.assertIn('The drive ran out of space during "Applying the PC fixes and features"', str(e))
        self.assertEqual(precheck.read_state(d)['done'], ['disc', 'extract', 'analyze', 'recompile', 'generate'],
                         'the saved record is the one before (written whole or not at all)')
        full['on'] = False; self.ran.clear()
        self.assertIsNone(self.run_engine(self.engine(d)))
        self.assertEqual(self.ran, ['check', 'patch', 'build', 'assets', 'install'])
        self.assert_finished(d)

    def test_update_drive_full_after_install_puts_the_old_game_back(self):
        # 1.2.3: the OSError, and the rollback's own save raised another one over it
        full = self.full_state()
        d = self.old_install(self.tmp / 'upd')
        e = self.run_engine(self.engine(d, update=True, fault=('install', lambda inst: full.update(on=True))))
        self.assertEqual(getattr(e, 'kind', None), 'disk_full', e)
        self.assertEqual((d / 'MechAssault 2.exe').read_text(), 'old-exe')
        self.assertEqual((d / 'pc_assets' / 'common.mgf').read_text(), 'old-mgf')
        self.assertEqual(list(d.rglob('*.previous')), [])
        st = precheck.read_state(d)
        self.assertTrue(st is None or not st.get('previous'), 'no record left asking to put back files that are back')
        self.assertTrue(precheck.is_install(d))
        full['on'] = False
        self.assertIsNone(self.run_engine(self.engine(d, update=True)))
        self.assert_finished(d)

    def test_drive_full_before_the_first_step(self):
        # 1.2.3: OSError from the first save -> "Something went wrong"
        full = self.full_state(); full['on'] = True
        d = self.tmp / 'new' / precheck.FOLDER_NAME
        e = self.run_engine(self.engine(d))
        self.assertEqual(getattr(e, 'kind', None), 'disk_full', e)
        self.assertFalse(d.exists(), 'a new install that never started leaves nothing')

    def test_cut_off_exe_copy_is_removed(self):
        d = self.old_install(self.tmp / 'upd')
        inst = install.Installer(None, d, update=True, log=self.logs.append)
        inst.state = {'done': [], 'update': True}; inst.work.mkdir(parents=True)
        build = inst.work / 'build'; build.mkdir(); (build / 'mechassault2_recomp.exe').write_bytes(b'MZ' + b'x' * 4096)
        inst.vs = inst.vcvars = inst.cmake = inst.ninja = self.tmp
        def copy_in(src, dst):
            Path(dst).write_bytes(b'MZ' + b'x' * 100); raise win_error(112, str(dst))
        inst.copy_in = copy_in
        with self.assertRaises(OSError) as c:
            inst.install()
        self.assertIsNotNone(install.os_stop(c.exception, 'x'))
        self.assertFalse((d / 'MechAssault 2.exe.new').exists(), '1.2.3 left the cut-off copy (about 100 MB) behind')
        self.assertTrue((d / 'MechAssault 2.exe.previous').exists())          # (run_steps -> _run puts it back)
        inst.restore_previous()
        self.assertEqual((d / 'MechAssault 2.exe').read_text(), 'old-exe')


# ---------------------------------------------------------------------------------------------------- two installers at once
class TwoAtOnce(Base):
    def test_second_installer_on_the_same_folder_stops_before_touching_it(self):
        d = self.tmp / 'new' / precheck.FOLDER_NAME
        go = threading.Event(); out = {}
        a = self.engine(d, block=('build', go))
        t = threading.Thread(target=lambda: out.update(e=self.run_engine(a)), daemon=True); t.start()
        for _ in range(300):
            if 'build' in self.ran: break
            time.sleep(0.02)
        self.assertIn('build', self.ran)
        state = (d / '_work' / 'state.json').read_bytes()
        n = len(self.ran)
        e = self.run_engine(self.engine(d))
        self.assertEqual(getattr(e, 'kind', None), 'busy', e)
        self.assertEqual(str(e), install.BUSY_TEXT % d.resolve())
        self.assertEqual(len(self.ran), n, 'the second installer ran no step')
        self.assertEqual((d / '_work' / 'state.json').read_bytes(), state, 'and wrote nothing')
        go.set(); t.join(30)
        self.assertIsNone(out['e'])
        self.assert_finished(d)
        self.assertIsNone(self.run_engine(self.engine(d, update=True)), 'the folder is free again once the first one ended')

    def test_another_process_sees_the_folder_in_use(self):
        d = self.tmp / ODD / precheck.FOLDER_NAME; d.mkdir(parents=True)
        code = ('import sys; sys.path.insert(0, %r); import install; print(install.FolderGuard(%r).acquire())'
                % (str(REPO / 'kit' / 'installer'), str(d)))
        ask = lambda: subprocess.run([sys.executable, '-B', '-c', code], capture_output=True, text=True, encoding='utf-8',
                                     timeout=120, creationflags=NO_WINDOW).stdout.strip()
        g = install.FolderGuard(d)
        self.assertTrue(g.acquire())
        try:
            self.assertEqual(ask(), 'False')
            self.assertTrue(install.FolderGuard(self.tmp / 'other').acquire(), 'another folder is free')
        finally:
            g.release()
        self.assertEqual(ask(), 'True')

    def test_same_folder_written_differently_is_the_same_folder(self):
        d = self.tmp / 'Game'; d.mkdir()
        g = install.FolderGuard(d); self.assertTrue(g.acquire())
        try:
            self.assertFalse(install.FolderGuard(str(d).upper() + '\\').acquire())
        finally:
            g.release()

    def test_uninstall_and_rollback_wait_for_the_running_installer(self):
        d = self.old_install(self.tmp / 'game')
        g = install.FolderGuard(d.resolve()); self.assertTrue(g.acquire())
        try:
            for fn in (lambda: install.uninstall(d, log=self.logs.append), lambda: install.rollback(d, log=self.logs.append)):
                with self.assertRaises(install.Stop) as c: fn()
                self.assertEqual(c.exception.kind, 'busy')
            self.assertTrue(precheck.is_install(d), 'nothing deleted')
        finally:
            g.release()

    def test_a_broken_guard_never_blocks_an_install(self):
        with mock.patch.object(install.ctypes, 'WinDLL', side_effect=OSError('no kernel32')):
            self.assertTrue(install.FolderGuard(self.tmp).acquire())

    def test_the_window_names_the_stop(self):
        src = (REPO / 'kit' / 'installer' / 'gui.py').read_text(encoding='utf-8')
        self.assertIn("'busy': ('Another installer is using this folder'", src)


# ---------------------------------------------------------------------------------------------------- locked / read-only
class Locked(Base):
    def hold(self, path):
        """Open `path` the way a running game or a scanner does: reads shared, no delete or rename. Returns a closer."""
        k = ctypes.WinDLL('kernel32', use_last_error=True)
        k.CreateFileW.restype = ctypes.c_void_p
        k.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
        h = k.CreateFileW(str(path), 0x80000000, 1, None, 3, 0x80, None)      # GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING
        self.assertNotIn(h, (None, ctypes.c_void_p(-1).value))
        return lambda: k.CloseHandle(ctypes.c_void_p(h))

    def test_update_while_the_exe_is_held_open(self):
        d = self.old_install(self.tmp / 'game')
        mock.patch.object(install.time, 'sleep', lambda s: None).start()      # (retry_io's waits)
        close = self.hold(d / 'MechAssault 2.exe')
        try:
            e = self.run_engine(self.engine(d, update=True))
        finally:
            close()
        self.assertEqual(getattr(e, 'kind', None), 'access_denied', e)
        self.assertIn('MechAssault 2.exe', str(e))
        self.assertEqual((d / 'MechAssault 2.exe').read_text(), 'old-exe', 'the old game is left as it was')
        self.assertEqual((d / 'pc_assets' / 'common.mgf').read_text(), 'old-mgf')
        self.assertEqual(list(d.rglob('*.previous')), [])
        self.assertIsNone(self.run_engine(self.engine(d, update=True)), 'closed: Try again finishes')
        self.assert_finished(d)

    def icacls(self, *args):
        subprocess.run(['icacls'] + [str(a) for a in args], capture_output=True, timeout=60, creationflags=NO_WINDOW)

    def test_new_install_into_a_folder_without_write_access(self):
        d = self.tmp / 'locked'; d.mkdir()
        self.icacls(d, '/deny', '*S-1-1-0:(OI)(CI)(WD,AD)')                  # Everyone: no new files or folders (an admin's folder)
        try:
            self.assertIn('readonly', {f.code for f in precheck.check_folder(str(d)).findings})
            e = self.run_engine(self.engine(d))
            self.assertEqual(getattr(e, 'kind', None), 'access_denied', e)
            self.assertIn('Choose a folder you can write to', str(e))
            self.assertEqual(self.ran, [])
        finally:
            self.icacls(d, '/remove:d', '*S-1-1-0')
        self.assertEqual(list(d.iterdir()), [], 'nothing left behind')

    def test_a_folder_this_account_cannot_even_list(self):
        # 1.2.3: PermissionError [WinError 5] out of the window's folder check
        d = self.tmp / 'nolist'; d.mkdir()
        self.icacls(d, '/deny', '*S-1-1-0:(RD)')
        try:
            r = precheck.check_folder(str(d))
            self.assertIn('readonly', {f.code for f in r.findings})
            e = self.run_engine(self.engine(d))
            self.assertEqual((getattr(e, 'kind', None), getattr(e, 'code', None)), ('folder', 'readonly'), e)
        finally:
            self.icacls(d, '/remove:d', '*S-1-1-0')
        self.assertEqual(list(d.iterdir()), [])


# ---------------------------------------------------------------------------------------------------- damaged install
class Damaged(Base):
    def test_window_offers_repair_when_the_exe_is_gone(self):
        # 1.2.3: install_relation 'none' and check_folder "This folder already has other files" (notempty)
        d = self.old_install(self.tmp / 'game', kit=install.KIT_ID)
        (d / 'MechAssault 2.exe').unlink()                                      # (quarantined by antivirus)
        self.assertEqual(precheck.damaged_install(d), ['MechAssault 2.exe'])
        self.assertEqual(install.install_relation(d), 'same')                   # -> the window's Repair
        r = precheck.check_folder(str(d))
        self.assertNotIn('notempty', {f.code for f in r.findings})
        self.assertEqual(r.existing, 'install')
        self.assertEqual(install.launcher_plan(d), 'update', 'RecompLauncher repairs it (never "built")')

    def test_engine_repairs_a_missing_exe(self):
        # 1.2.3: Stop 'folder'/'notempty' ("The install folder ... is not empty")
        d = self.old_install(self.tmp / 'game')
        (d / 'MechAssault 2.exe').unlink()
        self.assertIsNone(self.run_engine(self.engine(d)))
        self.assertIn('build', self.ran); self.assertIn('install', self.ran)
        self.assertNotIn('disc', self.ran, 'the game files are intact: no disc needed')
        self.assertTrue(any('is missing MechAssault 2.exe: it is repaired' in l for l in self.logs))
        self.assert_finished(d)

    def test_update_repairs_missing_pc_assets(self):
        # 1.2.3: "There is no MechAssault 2 Expanded install in ... to update."
        d = self.old_install(self.tmp / 'game')
        shutil.rmtree(d / 'pc_assets')
        self.assertIsNone(self.run_engine(self.engine(d, update=True)))
        self.assertEqual((d / 'pc_assets' / 'common.mgf').read_text(), 'new-mgf')
        self.assert_finished(d)

    def test_missing_game_files_need_the_disc(self):
        d = self.old_install(self.tmp / 'game')
        shutil.rmtree(d / 'game_files')
        self.assertEqual(install.install_relation(d), 'older')
        inst = self.engine(d, update=True)
        inst.check = lambda: (_ for _ in ()).throw(install.Stop('disc?', 'disc')) if inst.need_disc() else None
        e = self.run_engine(inst)
        self.assertEqual(getattr(e, 'kind', None), 'disc')
        self.assertEqual((d / 'MechAssault 2.exe').read_text(), 'old-exe')

    def test_truncated_exe_is_replaced(self):
        d = self.old_install(self.tmp / 'game')
        (d / 'MechAssault 2.exe').write_bytes(b'MZ')
        self.assertIsNone(self.run_engine(self.engine(d, update=True)))
        self.assert_finished(d)

    def test_a_damaged_install_can_be_uninstalled(self):
        # 1.2.3: "... is not a MechAssault 2 Expanded install, so nothing was deleted."
        d = self.old_install(self.tmp / 'game')
        (d / 'MechAssault 2.exe').unlink()
        res = install.uninstall(d, log=self.logs.append)
        self.assertFalse(d.exists(), res)
        other = self.tmp / 'other'; other.mkdir(); (other / 'MechAssault 2.exe').write_text('x')
        with self.assertRaises(install.Stop): install.uninstall(other, log=self.logs.append)
        self.assertTrue((other / 'MechAssault 2.exe').exists())

    def test_a_folder_of_other_files_is_still_refused(self):
        d = self.tmp / 'mine'; d.mkdir()
        (d / 'MechAssault 2.exe').write_text('someone else\'s'); (d / 'notes.txt').write_text('x')
        self.assertEqual(precheck.damaged_install(d), [])
        self.assertEqual(install.install_relation(d), 'none')
        e = self.run_engine(self.engine(d))
        self.assertEqual((getattr(e, 'kind', None), getattr(e, 'code', None)), ('folder', 'notempty'))
        self.assertEqual(self.ran, [])

    def test_a_damaged_stamp_and_no_manifest_is_not_taken_for_an_install(self):
        d = self.tmp / 'x'; d.mkdir(); (d / precheck.STAMP).write_text('[]')
        self.assertEqual(precheck.damaged_install(d), [])
        (d / install.MANIFEST).write_text('{"schema": 1, "files": {}}')
        self.assertEqual(len(precheck.damaged_install(d)), 3)


# ---------------------------------------------------------------------------------------------------- TEMP
class Temp(Base):
    def set_temp(self, value):
        for v in ('TEMP', 'TMP'):
            if value is None: os.environ.pop(v, None)
            else: os.environ[v] = value

    def test_a_deleted_temp_folder_is_made_again(self):
        gone = self.tmp / 'gone' / 'Temp'; self.set_temp(str(gone))
        self.assertEqual(precheck.ensure_temp(self.logs.append), str(gone))
        self.assertTrue(gone.is_dir()); self.assertEqual(os.environ['TMP'], str(gone))

    def test_temp_on_a_drive_that_is_gone(self):
        bad = missing_drive() + '\\RamDisk\\Temp'; self.set_temp(bad)
        got = precheck.ensure_temp(self.logs.append)
        want = str(self.tmp / 'appdata' / 'Temp')
        self.assertEqual((got, os.environ['TEMP'], os.environ['TMP']), (want, want, want))
        self.assertTrue(any('can\'t be used' in l and bad in l for l in self.logs), self.logs)
        self.assertEqual(Path(tempfile.gettempdir()), Path(want))

    def test_temp_not_set(self):
        self.set_temp(None)
        self.assertEqual(precheck.ensure_temp(), str(self.tmp / 'appdata' / 'Temp'))

    def test_a_working_temp_on_another_drive_is_kept(self):
        other = Path(os.environ.get('SystemDrive', 'C:') + '\\') if Path(self.tmp).anchor.upper() != os.environ.get('SystemDrive', 'C:').upper() + '\\' else None
        t = self.tmp / 'temp-elsewhere'; t.mkdir(); self.set_temp(str(t))
        self.assertEqual(precheck.ensure_temp(), str(t))
        self.assertEqual(os.environ['TEMP'], str(t))
        if other: self.assertNotEqual(Path(os.environ['TEMP']).anchor.upper(), other.anchor.upper())

    def test_only_the_broken_one_is_replaced(self):
        good = self.tmp / 'good'; good.mkdir()
        os.environ['TEMP'] = str(good); os.environ['TMP'] = missing_drive() + '\\x'
        precheck.ensure_temp()
        self.assertEqual((os.environ['TEMP'], os.environ['TMP']), (str(good), str(good)))

    def test_no_usable_folder_at_all_changes_nothing(self):
        bad = missing_drive() + '\\t'; self.set_temp(bad)
        with mock.patch.object(precheck, '_usable_dir', lambda p: False):
            self.assertEqual(precheck.ensure_temp(), '')
        self.assertEqual(os.environ['TEMP'], bad)

    def test_the_tools_of_an_install_get_a_usable_temp(self):
        self.set_temp(missing_drive() + '\\Temp')
        seen = {}
        d = self.tmp / 'new' / precheck.FOLDER_NAME
        inst = self.engine(d, fault=('build', lambda i: seen.update(tmp=os.environ['TMP'], temp=os.environ['TEMP'])))
        self.assertIsNone(self.run_engine(inst))
        self.assertTrue(Path(seen['tmp']).is_dir() and Path(seen['temp']).is_dir(), seen)

    def test_the_real_compiler_with_temp_on_a_missing_drive(self):
        try:
            vcvars, _, _, vs = install.find_visual_studio()
        except install.Stop:
            self.skipTest('no Visual Studio with the C++ tools on this PC')
        src = self.tmp / 'a.c'; src.write_text('int main(void) { return 0; }\n')
        script = self.tmp / 'cl.cmd'
        script.write_text('\r\n'.join(['@echo off', 'call "%s" >nul || exit /b 1' % vcvars,
                                       'cl /nologo /O2 /GL a.c /Fea.exe || exit /b 1', '']), encoding='utf-8')
        env = dict(os.environ); env['PATH'] = str(Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) /
                                                     'Microsoft Visual Studio' / 'Installer') + os.pathsep + env.get('PATH', '')
        bad = missing_drive() + '\\RamDisk\\Temp'
        env['TEMP'] = env['TMP'] = bad
        r = subprocess.run(['cmd.exe', '/d', '/c', str(script)], cwd=str(self.tmp), env=env, capture_output=True, timeout=600,
                           creationflags=NO_WINDOW)
        out = r.stdout.decode('utf-8', 'replace')
        self.assertNotEqual(r.returncode, 0); self.assertIn('C1083', out)          # what 1.2.3's build did
        self.assertTrue(install.path_error(out.splitlines()), '... and read it as a path error (the pointless plain-folder retry)')
        self.set_temp(bad)
        precheck.ensure_temp()
        env['TEMP'], env['TMP'] = os.environ['TEMP'], os.environ['TMP']
        r = subprocess.run(['cmd.exe', '/d', '/c', str(script)], cwd=str(self.tmp), env=env, capture_output=True, timeout=600,
                           creationflags=NO_WINDOW)
        self.assertEqual(r.returncode, 0, r.stdout.decode('utf-8', 'replace')[-2000:])
        self.assertTrue((self.tmp / 'a.exe').is_file())


@unittest.skipUnless(STUB.is_file(), 'build installer-exe/stub.exe first (installer-exe/build_stub.cmd)')
class StubTemp(Base):
    def installer(self):
        from test_stub import installer_with
        exe = self.tmp / 'MechAssault 2 Expanded Installer.exe'
        exe.write_bytes(installer_with([('installer/install.py', b'print(1)\n', 0), ('installer/gui.py', b'\n', 2)]))
        return exe

    def run_stub(self, exe, temp):
        env = dict(os.environ); env['TEMP'] = env['TMP'] = temp
        env.pop('MA2_SESSION_ID', None)
        r = subprocess.run([str(exe), '--help'], capture_output=True, timeout=120, env=env, cwd=str(self.tmp), creationflags=NO_WINDOW)
        logs = sorted((self.tmp / 'appdata' / 'MechAssault2' / 'Logs').glob('stub-*.log'))
        return r, (logs[-1].read_text(encoding='utf-8', errors='replace') if logs else ''), r.stderr.decode('utf-8', 'replace')

    def test_temp_on_a_drive_that_is_gone(self):
        # 1.2.3: "Cannot write to the temporary folder. If your antivirus is blocking it, allow %TEMP%\MA2RecompInstaller-*"
        bad = missing_drive() + '\\RamDisk\\Temp'
        r, log, err = self.run_stub(self.installer(), bad)
        alt = str(self.tmp / 'appdata' / 'Temp')
        self.assertIn('the temporary folder %s\\ can\'t be used' % bad, log)
        self.assertIn('unpacking to %s\\MA2RecompInstaller-' % alt, log)
        self.assertNotIn('Cannot write to the temporary folder', err + log)
        self.assertFalse(list(Path(alt).glob('MA2RecompInstaller-*')), 'the unpacked kit is removed when it ends')

    def test_a_deleted_temp_folder_is_made_again(self):
        gone = self.tmp / 'gone' / 'Temp'
        r, log, err = self.run_stub(self.installer(), str(gone))
        self.assertIn('unpacking to %s\\MA2RecompInstaller-' % gone, log)
        self.assertTrue(gone.is_dir())


# ---------------------------------------------------------------------------------------------------- code page
class CodePage(Base):
    """Bytes no code page reads the same way (0x81 is not a character in cp1252 and is not UTF-8 on its own): what a localized
    tool name or a process name looks like when the console code page and Python's differ."""
    def fake_run(self, data):
        real = subprocess.run
        def run(args, **kw):
            kw.pop('creationflags', None)
            return real([sys.executable, '-B', '-c', 'import sys; sys.stdout.buffer.write(%r)' % data], creationflags=NO_WINDOW, **kw)
        return run

    def test_visual_studio_name(self):
        # 1.2.3: UnicodeDecodeError out of compiler_state (the Systems check)
        vs = self.tmp / 'vs'
        with mock.patch.object(install, 'find_visual_studio', lambda choose=None: (vs / 'vcvars64.bat', vs / 'cmake.exe', vs / 'ninja.exe', vs)), \
             mock.patch.object(install.wine_host, 'use_clang', lambda: False), \
             mock.patch.object(install.subprocess, 'run', self.fake_run(b'Visual Studio \x81\x8d Build Tools 2026\r\n')):
            c = install.compiler_state()
        self.assertEqual(c['state'], 'ready')
        self.assertTrue(c['name'].startswith('Visual Studio ') and c['name'].endswith('Build Tools 2026'), c['name'])

    def test_visual_studio_installer_still_busy(self):
        # 1.2.3: the decode error was caught as "not busy", so Add parts went on while setup.exe was still at work
        data = b'"Lern\x81bung.exe","100","Console","1","1.000 K"\r\n"vs_installer.exe","200","Console","1","9.000 K"\r\n'
        with mock.patch.object(install.subprocess, 'run', self.fake_run(data)):
            self.assertTrue(install.vs_installer_busy())

    def test_graphics_card_name(self):
        with mock.patch.object(install.subprocess, 'run', self.fake_run(b'NVIDIA GeForce \x81 RTX, 8192 MiB\r\n')), \
             mock.patch.object(install.shutil, 'which', lambda n: sys.executable):
            self.assertIn('RTX', install.nvidia_gpu() or 'RTX')            # (a name or None; never an exception)


# ---------------------------------------------------------------------------------------------------- network
class Network(Base):
    def setUp(self):
        super().setUp()
        from mock_update import MockUpdate
        mock.patch.dict(os.environ, {'MA2_SELF_UPDATE_TEST': '1'}).start()
        self.srv = MockUpdate(b'MZ' + os.urandom(2 * 1024 * 1024 - 2), latest='1.2.5').start()
        os.environ['MA2_UPDATE_RELAY'] = self.srv.base; os.environ['MA2_SELF_UPDATE_GITHUB'] = self.srv.base
        self.tempdir = self.tmp / 'dl'; self.tempdir.mkdir()
        mock.patch.object(tempfile, 'tempdir', str(self.tempdir)).start()
        selfupdate._switched_off = False

    def tearDown(self):
        self.srv.stop()
        super().tearDown()

    def test_self_update_download_cut_off_halfway(self):
        d = self.old_install(self.tmp / 'game')
        before = {p.relative_to(d).as_posix(): p.read_bytes() for p in d.rglob('*') if p.is_file()}
        info = selfupdate.check('1.2.4', log=self.logs.append); self.assertTrue(info['ok'], info)
        self.srv.mode = 'drop'
        with self.assertRaises(selfupdate.UpdateError) as c:
            selfupdate.download(info, '1.2.4', log=self.logs.append, timeout=20)
        self.assertNotIn(c.exception.cause, ('mismatch', 'quarantine'), 'a cut connection is not reported as a bad file')
        self.assertTrue(selfupdate.message(c.exception) if hasattr(selfupdate, 'message') else True)
        self.assertEqual(list(self.tempdir.glob(selfupdate.TEMP_PREFIX + '*')), [], 'the partial download is deleted')
        self.assertEqual({p.relative_to(d).as_posix(): p.read_bytes() for p in d.rglob('*') if p.is_file()}, before, 'the install is untouched')
        self.srv.mode = 'ok'                                                    # the network is back: the same update works
        exe = selfupdate.download(info, '1.2.4', log=self.logs.append)
        self.assertEqual(exe.read_bytes(), self.srv.payload)


if __name__ == '__main__':
    unittest.main()
