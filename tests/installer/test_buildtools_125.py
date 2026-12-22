"""1.2.5 (player report MA2-AWA4KW): Microsoft's C++ Build Tools bootstrapper ended with exit code 1603 three times, and the window
showed the same "Install Microsoft's C++ tools" page again each time with no word that it failed.

  Text      1603 (Windows Installer: fatal error during installation) has its own advice in install.BUILD_TOOLS_EXIT; an unknown
            code keeps the general line with the code.
  Page      a failed Build Tools install (the one-click install, or an engine stop with a Build Tools exit code) is said on the
            C++ tools page: the code's own text (known and unknown codes), TRY AGAIN, a failure page (so Send report is there).
            From the second failure on, I'LL INSTALL THEM MYSELF is the main button and Try again a link. A declined
            administrator prompt is said but does not count; tools found ready clear it.
  Report    a report (precheck.collect_diagnostics; Report.exe when built) carries Microsoft's own logs of their newest run from
            %TEMP% (dd_bootstrapper_*, dd_setup_*, dd_installer_*): only that run, only when our buildtools-*.log is from around
            then, scrubbed like every other log, the newest 512 KB of each, 2 MB in all.

Nothing here touches the real %LOCALAPPDATA% or %TEMP%; every path is under tests/tmp. Python 3.13:
    py -3.13 -B -m unittest test_buildtools_125
"""
import collections, os, queue, shutil, subprocess, sys, tempfile, time, unittest, zipfile
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
REPO = HERE.parents[1]
WORK = HERE.parent
sys.path.insert(0, str(REPO / 'kit' / 'installer'))
import precheck, install                                                     # noqa: E402

AT, BS = chr(64), chr(92)                        # built at run time: the repo's own privacy scan must not find planted values here
MAIL = 'player.one' + AT + 'example.org'
FAKE_PROFILE = 'C:' + BS + 'Users' + BS + 'Player'
HELPER = REPO / 'report-helper' / 'MA2 Report.exe'
NO_WINDOW = 0x08000000
TEXT_1603 = ('Microsoft\'s Build Tools installer ran into an error. Repair "Build Tools" in the Visual Studio Installer, or install the '
             '"Desktop development with C++" workload yourself, then run this installer again.')
MISSING = {'state': 'missing', 'detail': 'none', 'code': 'missing', 'vs': None, 'name': ''}
U = collections.namedtuple('usage', 'total used free')


class Text(unittest.TestCase):
    def test_1603_has_its_own_advice(self):
        self.assertEqual(install.BUILD_TOOLS_EXIT[1603], (TEXT_1603, 'compiler'))
        self.assertEqual(install.build_tools_failure(1603), (TEXT_1603, 'compiler'))

    def test_unknown_code_keeps_the_general_line(self):
        text, kind = install.build_tools_failure(4242)
        self.assertEqual(kind, 'compiler')
        self.assertEqual(text, 'The Microsoft C++ Build Tools installation did not finish (exit code 4242).')

    def test_the_stop_uses_the_same_text(self):
        work = WORK / 'tmp' / ('bt125-%d' % os.getpid()); work.mkdir(parents=True, exist_ok=True)
        try:
            def fake_fetch(url, dest, *a, **k):
                Path(dest).write_bytes(b'MZ')
            with mock.patch.object(install.dl, 'fetch', fake_fetch), \
                 mock.patch.object(install.wine_host, 'use_clang', lambda: False), \
                 mock.patch.object(install.shutil, 'disk_usage', lambda p: U(100 * precheck.GB, 50 * precheck.GB, 50 * precheck.GB)), \
                 mock.patch.object(install, 'microsoft_signed', lambda p: True), \
                 mock.patch.object(install, 'reboot_pending', lambda: {'windows': False, 'vs': False}), \
                 mock.patch.object(install, 'run_elevated', lambda *a, **k: 1603):
                with self.assertRaises(install.Stop) as cm:
                    install.install_build_tools(work, lambda line: None)
            stop = cm.exception
            self.assertEqual((stop.kind, stop.code), ('compiler', 1603))
            self.assertTrue(str(stop).startswith(TEXT_1603 + ' (Build Tools exit code 1603.)'), str(stop))
        finally:
            shutil.rmtree(work, ignore_errors=True)


class Page(unittest.TestCase):
    """gui.App's C++ tools flow without a window: show_stop records the page, bg runs at once."""
    def setUp(self):
        import gui
        self.gui = gui
        a = gui.App.__new__(gui.App)
        a.facts = {'compiler': dict(MISSING)}; a.q = queue.Queue(); a.launcher = None
        a.tools_fail = None; a.tools_fails = 0; a.failed = None; a.tools_busy = False; a.tools_cancel = False
        a.model = None; a.inst = None; a.screen = 'stop'; a.slow = ''
        a.pages = []; a.started = 0
        a.show_stop = lambda **kw: a.pages.append(kw)
        a.bg = self.bg
        a.waiting = lambda text: None
        a.render = lambda: None
        a.web = lambda url: None
        a.start = lambda: setattr(a, 'started', a.started + 1)
        self.app = a
        self.state = dict(MISSING)
        self.tmp = Path(tempfile.mkdtemp(prefix='ma2bt125-', dir=str(WORK / 'tmp')))
        for p in (mock.patch.dict(os.environ, {'LOCALAPPDATA': str(self.tmp / 'appdata'), 'TEMP': str(self.tmp / 'Temp')}),
                  mock.patch.object(install, 'compiler_state', lambda choose=None: dict(self.state)),
                  mock.patch.object(gui.shutil, 'disk_usage', lambda p: U(100 * precheck.GB, 50 * precheck.GB, 50 * precheck.GB))):
            p.start()

    def tearDown(self):
        mock.patch.stopall()
        shutil.rmtree(self.tmp, ignore_errors=True)

    @staticmethod
    def bg(fn, cb):
        try: res = fn()
        except Exception as e: res = e
        cb(res)

    def one_click(self, exc):
        def fake(work, log, cancelled=lambda: False):
            log('  downloading Microsoft C++ Build Tools installer: https://aka.ms/x')
            raise exc
        with mock.patch.object(install, 'install_build_tools', fake):
            self.app.install_tools()
        return self.app.pages[-1]

    def stop_1603(self):
        text, kind = install.build_tools_failure(1603)
        return install.Stop('%s (Build Tools exit code 1603.) ' % text + install.NO_COMPILER, kind, 1603)

    def assert_failure_page(self, page):
        self.assertEqual(page['style'], 'failed')               # scr_stop: a failure page with Help has the Send report button
        self.assertTrue(page['help'])
        self.assertEqual(page['kicker'], 'COULDN\'T FINISH')

    def test_first_failure_is_said_on_the_tools_page(self):
        page = self.one_click(self.stop_1603())
        self.assert_failure_page(page)
        self.assertEqual(page['head'], 'Microsoft\'s C++ tools didn\'t install')
        self.assertEqual(page['body'], TEXT_1603)
        self.assertEqual(page['primary'][0], 'TRY AGAIN')
        self.assertEqual(page['primary'][1], self.app.install_tools)
        self.assertIn('I\'ll install them myself', [l for l, _ in page['links']])
        self.assertIn('exit code 1603', page['details'])
        self.assertEqual(self.app.failed[0], 'compiler')         # the report says what failed
        logs = list(precheck.logs_dir().glob('buildtools-*.log'))
        self.assertEqual(len(logs), 1); self.assertIn('FAILED:', logs[0].read_text(encoding='utf-8'))

    def test_unknown_code_is_said_too(self):
        page = self.one_click(install.Stop('x (Build Tools exit code 4242.) ' + install.NO_COMPILER, 'compiler', 4242))
        self.assert_failure_page(page)
        self.assertEqual(page['body'], 'The Microsoft C++ Build Tools installation did not finish (exit code 4242).')

    def test_failure_before_their_installer_ran_says_its_own_words(self):
        page = self.one_click(install.Stop('Could not download the Microsoft C++ Build Tools: no internet connection. ' + install.NO_COMPILER, 'network'))
        self.assertEqual(page['body'], 'Could not download the Microsoft C++ Build Tools: no internet connection.')
        page = self.one_click(RuntimeError('boom'))
        self.assertEqual(page['body'], self.gui.App.TOOLS_FAILED_BODY)

    def test_second_failure_makes_install_yourself_the_main_action(self):
        self.one_click(self.stop_1603())
        page = self.one_click(self.stop_1603())
        self.assert_failure_page(page)
        self.assertEqual(page['head'], 'Microsoft\'s C++ tools still didn\'t install')
        self.assertEqual(page['body'], TEXT_1603)
        self.assertEqual(page['primary'][0], 'I\'LL INSTALL THEM MYSELF')
        self.assertEqual(page['primary'][1], self.app.manual_tools)
        self.assertIn(('Try again', self.app.install_tools), page['links'])
        page = self.one_click(install.Stop('y (Build Tools exit code 77.) ', 'compiler', 77))      # the third: still the same, its own text
        self.assertEqual(page['primary'][0], 'I\'LL INSTALL THEM MYSELF'); self.assertIn('exit code 77', page['body'])

    def test_declined_prompt_is_said_but_does_not_count(self):
        uac = install.Stop('The Build Tools installation was cancelled at the administrator prompt (Windows asks for approval; '
                           'choose Yes to install them). ' + install.NO_COMPILER, 'compiler', 'uac')
        page = self.one_click(uac)
        self.assertIn('administrator prompt', page['body']); self.assertEqual(page['primary'][0], 'TRY AGAIN')
        page = self.one_click(self.stop_1603())
        self.assertEqual(page['primary'][0], 'TRY AGAIN')          # the first real failure

    def test_engine_stop_with_a_build_tools_code_is_said(self):
        # the 1.2.4 path: kind 'compiler' -> check again -> after_compiler showed the plain install page
        stop = self.stop_1603()
        self.app.stopped('compiler', str(stop), 1603)
        page = self.app.pages[-1]
        self.assert_failure_page(page); self.assertEqual(page['body'], TEXT_1603)
        self.app.stopped('compiler', str(stop), 1603)
        self.assertEqual(self.app.pages[-1]['primary'][0], 'I\'LL INSTALL THEM MYSELF')

    def test_plain_page_without_a_failure_and_cleared_when_ready(self):
        self.app.after_compiler(dict(MISSING))
        page = self.app.pages[-1]
        self.assertEqual(page['head'], 'Install Microsoft\'s C++ tools'); self.assertEqual(page['style'], 'needs')
        self.one_click(self.stop_1603())
        self.state = {'state': 'ready', 'vs': 'x', 'name': 'Fake', 'detail': '', 'code': None}
        self.app.recheck_compiler()
        self.assertEqual(self.app.started, 1); self.assertIsNone(self.app.tools_fail); self.assertEqual(self.app.tools_fails, 0)
        self.app.after_compiler(dict(MISSING))
        self.assertEqual(self.app.pages[-1]['head'], 'Install Microsoft\'s C++ tools')

    def test_a_reboot_or_cancel_is_not_a_failure(self):
        with mock.patch.object(self.app, 'show_restart', create=True) as restart, mock.patch.object(self.app, 'go', create=True) as go:
            def fake(work, log, cancelled=lambda: False): raise install.Stop(install.REBOOT, 'compiler', 'reboot')
            with mock.patch.object(install, 'install_build_tools', fake): self.app.install_tools()
            restart.assert_called_once()
            def fake2(work, log, cancelled=lambda: False): raise install.Stop('Cancelled.', 'cancelled')
            with mock.patch.object(install, 'install_build_tools', fake2): self.app.install_tools()
            go.assert_called_once_with('setup')
        self.assertIsNone(self.app.tools_fail); self.assertEqual(self.app.pages, [])


class Window(unittest.TestCase):
    """The page in the real (transparent, never activated) window: SEND REPORT and the main button are there, and the links sit
    below the body (scr_stop moves them down for a body of four lines or more)."""
    def test_page_layout(self):
        import rig
        root, app = rig.make()
        try:
            stop = install.Stop('%s (Build Tools exit code 1603.) ' % TEXT_1603 + install.NO_COMPILER, 'compiler', 1603)
            for n, label in ((1, 'TRY AGAIN'), (2, 'I\'LL INSTALL THEM MYSELF')):
                app.note_tools_failure(stop)
                self.assertEqual(app.tools_fails, n)
                app.tools_failed_stop(); rig.pump(root, 0.2)
                self.assertEqual(app.screen, 'stop')
                self.assertEqual(app.primary.text, label)
                self.assertIn('send', app.w)                                     # Send report (or Save report without a relay)
                body = [i for i in app.cv.find_withtag('s') if app.cv.type(i) == 'text' and app.cv.itemcget(i, 'text') == TEXT_1603]
                self.assertEqual(len(body), 1)
                bottom = app.cv.bbox(body[0])[3]
                link = app.w['stop_link0']
                self.assertGreater(link.winfo_y(), bottom, 'the links sit below the body')
                if os.environ.get('MA2_SHOTS'): rig.snap(root, os.path.join(os.environ['MA2_SHOTS'], 'tools-failed-%d.png' % n))
        finally:
            root.destroy()


class SetupLogs(unittest.TestCase):
    """Microsoft's dd_*.log files in a report: the newest run only, scrubbed, capped."""
    def setUp(self):
        (WORK / 'tmp').mkdir(exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix='ma2dd125-', dir=str(WORK / 'tmp')))
        self.temp = self.tmp / 'Temp'; self.temp.mkdir()
        mock.patch.dict(os.environ, {'LOCALAPPDATA': str(self.tmp / 'appdata'), 'TEMP': str(self.temp), 'TMP': str(self.temp)}).start()
        self.logs = precheck.logs_dir(); self.logs.mkdir(parents=True)
        self.now = time.time() - 600

    def tearDown(self):
        mock.patch.stopall()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def put(self, name, text, age=0.0, folder=None, encoding='utf-8'):
        f = (folder or self.temp) / name
        f.write_bytes((b'\xff\xfe' if encoding == 'utf-16-le' else b'') + text.encode(encoding))
        os.utime(f, (self.now - age, self.now - age))
        return f

    def ours(self, name='buildtools-20261207-100000.log', age=-5):
        """Our own Build Tools log in %LOCALAPPDATA%\\MechAssault2\\Logs."""
        return self.put(name, 'Build Tools installer exit code 1603\n', age=age, folder=self.logs)

    def private_line(self, i=0):
        return ('[%04d] Log path %s%sAppData%sLocal%sTemp%sdd_setup.log, account %s, error 0x80070643 (1603)\n'
                % (i, FAKE_PROFILE, BS, BS, BS, BS, MAIL))

    def plant(self, big=False):
        self.ours()
        old = self.private_line() + 'OLD RUN\n'
        self.put('dd_bootstrapper_20261207090000.log', old, age=3000)
        self.put('dd_setup_20261207090010.log', old, age=2990)
        body = self.private_line() * (20000 if big else 3)            # ~2.6 MB each when big
        self.put('dd_bootstrapper_20261207100000.log', 'BOOT START\n' + body + 'BOOT END\n', age=0)
        self.put('dd_setup_20261207100005.log', 'SETUP START\n' + body + 'SETUP END\n', age=20)
        self.put('dd_setup_20261207100005_errors.log', 'ERRORS START\n' + body + 'ERRORS END\n', age=21)
        self.put('dd_installer_20261207100003.log', 'INSTALLER START\n' + body + 'INSTALLER END\n', age=40, encoding='utf-16-le')
        self.put('dd_client_20261207100003.log', 'not one of ours\n', age=1)
        if big:                                                        # five of 2.6 MB: more than the 2 MB in all
            self.put('dd_setup_20261207100005_001_Microsoft.VisualStudio.log', 'MORE START\n' + body + 'MORE END\n', age=30)

    def collect(self):
        res = precheck.collect_diagnostics(self.tmp / 'Games' / 'none', self.tmp / 'out', version='1.2.5', kit_id='x', gpus=[],
                                           scrub=True, name_prefix='MA2-report')
        with zipfile.ZipFile(res['path']) as z:
            got = {n: z.read(n).decode('utf-8') for n in z.namelist() if n.startswith('buildtools/')}
            system = z.read('system.txt').decode('utf-8')
        return res, got, system

    def test_newest_run_only_and_scrubbed(self):
        self.plant()
        res, got, system = self.collect()
        self.assertEqual(sorted(got), ['buildtools/dd_bootstrapper_20261207100000.log', 'buildtools/dd_installer_20261207100003.log',
                                       'buildtools/dd_setup_20261207100005.log', 'buildtools/dd_setup_20261207100005_errors.log'])
        self.assertIn('logs/buildtools-20261207-100000.log', res['members'])
        for name, text in got.items():
            self.assertNotIn('OLD RUN', text)
            self.assertNotIn('Player', text, name); self.assertNotIn(MAIL, text, name); self.assertNotIn(AT, text, name)
            self.assertIn('Users' + BS + '<user>', text, name); self.assertIn('<email>', text, name)
            self.assertIn('0x80070643', text)
        self.assertTrue(got['buildtools/dd_installer_20261207100003.log'].startswith('INSTALLER START'))   # UTF-16 read as text
        self.assertIn('buildtools/dd_setup_20261207100005.log', system)                                 # listed under Included

    def test_size_caps(self):
        self.plant(big=True)
        res, got, system = self.collect()
        sizes = {n: len(t.encode('utf-8')) for n, t in got.items()}
        for n, s in sizes.items(): self.assertLessEqual(s, precheck.DD_LOG_TAIL, n)
        self.assertLessEqual(sum(sizes.values()), precheck.DD_LOG_TOTAL)
        self.assertGreaterEqual(sum(sizes.values()), precheck.DD_LOG_TOTAL * 3 // 4)       # the budget is used, not wasted
        newest = got['buildtools/dd_bootstrapper_20261207100000.log']
        self.assertTrue(newest.rstrip().endswith('BOOT END'))         # the newest part is kept
        self.assertTrue(newest.startswith('['), newest[:40])          # from a whole line
        self.assertIn('only its newest 512 KB', system)
        self.assertEqual(len(got), 5)
        self.assertLess(sizes['buildtools/dd_installer_20261207100003.log'], precheck.DD_LOG_TAIL)   # the oldest: what was left

    def test_file_count_cap(self):
        for i in range(precheck.DD_LOG_FILES + 5): self.put('dd_setup_20261207100005_%03d.log' % i, 'line %d\n' % i, age=i)
        self.assertEqual(len(precheck.build_tools_setup_logs(near=self.now)), precheck.DD_LOG_FILES)

    def test_not_without_our_build_tools_log_or_far_from_it(self):
        self.plant()
        (self.logs / 'buildtools-20261207-100000.log').unlink()
        res, got, system = self.collect()
        self.assertEqual(got, {})
        self.ours('buildtools-20261206-100000.log', age=6 * 3600)          # our run: six hours before theirs
        res, got, system = self.collect()
        self.assertEqual(got, {}); self.assertIn('no Microsoft setup logs', system)

    def test_none_found_is_a_note(self):
        self.ours()
        res, got, system = self.collect()
        self.assertEqual(got, {}); self.assertIn('no Microsoft setup logs (dd_*.log)', system)


    def test_launcher_pointer_log_does_not_take_a_game_log_place(self):
        """Issue #5: RecompLauncher's own capture holds only the [LOG] line once the game keeps its dated log; the report takes the
        three newest real runs instead."""
        self.put('mechassault2-pc-recomp.log', "[LOG] this run's log is 20261207-101500-4242.log in the game's Logs folder\n",
                 age=-10, folder=self.logs)
        for i, name in enumerate(('20261207-101500-4242.log', '20261207-100000-11.log', '20261207-090000-12.log', '20261206-090000-13.log')):
            self.put(name, '[LAUNCH] build version=1.2.5\n[PACING] t=20\n', age=i * 600, folder=self.logs)
        res, got, system = self.collect()
        logs = sorted(n for n in res['members'] if n.startswith('logs/'))
        self.assertEqual(logs, ['logs/20261207-090000-12.log', 'logs/20261207-100000-11.log', 'logs/20261207-101500-4242.log'])
        self.assertTrue(precheck.pointer_log(self.logs / 'mechassault2-pc-recomp.log'))
        self.assertFalse(precheck.pointer_log(self.logs / '20261207-101500-4242.log'))


class HelperSetupLogs(SetupLogs):
    """The same through Report.exe (report-helper/report.c), when it is built."""
    def setUp(self):
        if not HELPER.is_file(): self.skipTest('build the helper first: report-helper\\build_report.cmd')
        super().setUp()

    def collect(self):
        data = self.tmp / 'appdata' / 'MechAssault2'
        inst = self.tmp / 'Games' / 'MechAssault 2'; inst.mkdir(parents=True, exist_ok=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith(('MA2_REPORT', 'RECOMP_'))}
        env.update(MA2_REPORT_DATA_DIR=str(data), MA2_REPORT_INSTALL_DIR=str(inst), MA2_REPORT_RELAY='', TEMP=str(self.temp), TMP=str(self.temp))
        tf = self.tmp / 'text.txt'; tf.write_text('Build Tools failed', encoding='utf-8')
        rf = self.tmp / 'result.txt'
        subprocess.run([str(HELPER), '--game', '--text-file', str(tf), '--result', str(rf)], env=env, timeout=120,
                       creationflags=NO_WINDOW, capture_output=True)
        zips = sorted((data / 'Diagnostics').glob('MA2-report-*.zip'))
        self.assertTrue(zips, rf.read_text(encoding='utf-8') if rf.is_file() else 'no result file')
        with zipfile.ZipFile(zips[-1]) as z:
            members = z.namelist()
            got = {n: z.read(n).decode('utf-8') for n in members if n.startswith('buildtools/')}
            system = z.read('system.txt').decode('utf-8')
        for f in zips: f.unlink()
        return {'members': members}, got, system

    def test_file_count_cap(self):
        self.skipTest('the Python helper function only')

    def test_newest_run_only_and_scrubbed(self):
        self.plant()
        res, got, system = self.collect()
        self.assertEqual(sorted(got), ['buildtools/dd_bootstrapper_20261207100000.log', 'buildtools/dd_installer_20261207100003.log',
                                       'buildtools/dd_setup_20261207100005.log', 'buildtools/dd_setup_20261207100005_errors.log'])
        for name, text in got.items():
            self.assertNotIn('OLD RUN', text)
            self.assertNotIn('Player', text, name); self.assertNotIn(MAIL, text, name)
            self.assertIn('0x80070643', text)
        self.assertTrue(got['buildtools/dd_installer_20261207100003.log'].startswith('INSTALLER START'))


if __name__ == '__main__':
    unittest.main(verbosity=2)
