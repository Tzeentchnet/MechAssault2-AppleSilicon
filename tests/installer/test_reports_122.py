"""1.2.2 report lines (plan item 6): the install folder's top-level names, and a report made while an install runs says so
instead of looking like a run that ended without a stop."""
import os, sys, unittest, zipfile
from pathlib import Path
from unittest import mock
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (never the real %LOCALAPPDATA%\MechAssault2)
import test_v116                                           # noqa: E402  (its planted install and paths)
from test_v116 import precheck, report                     # noqa: E402


class Folder(test_v116.Tmp):
    plant = test_v116.Bundle.plant

    def test_folder_line_names_top_level_items(self):
        d = self.tmp / 'f'; (d / '_work').mkdir(parents=True); (d / 'game.exe').write_bytes(b'x'); (d / 'Docs').mkdir()
        self.assertEqual(precheck.folder_line(d), 'Install folder: 3 item(s): _work/, Docs/, game.exe')

    def test_folder_line_missing_empty_and_capped(self):
        self.assertEqual(precheck.folder_line(self.tmp / 'nope'), 'Install folder: missing')
        e = self.tmp / 'e'; e.mkdir(); self.assertEqual(precheck.folder_line(e), 'Install folder: empty')
        for i in range(45): (e / ('f%02d' % i)).write_bytes(b'')
        line = precheck.folder_line(e)
        self.assertTrue(line.startswith('Install folder: 45 item(s): f00, f01'), line); self.assertTrue(line.endswith('f39 and 5 more'), line)

    def test_summary_and_system_txt_have_the_folder(self):
        env, dest, local = self.plant()
        with mock.patch.dict(os.environ, env):
            lines = precheck.report_summary(dest, None, '1.2.2', 'abc', [])
            res = report.make_and_send(dest, local / 'Diagnostics', send_it=False, gpus=[])
        self.assertTrue(any(l.startswith('Install folder: ') and 'item(s)' in l for l in lines), lines)
        with zipfile.ZipFile(res['path']) as z: system = z.read('system.txt').decode('utf-8')
        self.assertIn('item(s): ', system)


class Installing(test_v116.Tmp):
    plant = test_v116.Bundle.plant
    ST = {'done': ['check', 'disc'], 'last_step': 'extract', 'in_progress': 'build'}

    def test_running_install_is_not_an_unclean_end(self):
        env, dest, local = self.plant()
        with mock.patch.dict(os.environ, env):
            lines = precheck.report_summary(dest, dict(self.ST), '1.2.2', 'abc', [], installing=True)
            facts = precheck.diagnostics_facts(dest, dict(self.ST), [], installing=True)
        text = '\n'.join(lines + facts)
        self.assertIn('Report made while the install was running (step build)', text)
        self.assertNotIn('ended without a stop', text)

    def test_earlier_unclean_end_still_shown(self):
        st = dict(self.ST, last_unclean={'step': 'extract', 'time': '2026-11-26T10:00:00'})
        lines = precheck.report_summary(self.tmp, st, '1.2.2', 'abc', [], installing=True)
        facts = precheck.diagnostics_facts(self.tmp, st, [], installing=True)
        self.assertIn('Earlier run: ended without a stop during extract', lines)
        self.assertTrue(any(l.startswith('Earlier run: ended without a stop') and 'during extract' in l for l in facts), facts)

    def test_not_installing_is_as_before(self):
        lines = precheck.report_summary(self.tmp, dict(self.ST), '1.2.2', 'abc', [])
        self.assertIn('Last run: ended without a stop during build', lines)
        self.assertFalse(any('while the install was running' in l for l in lines))

    def test_make_and_send_passes_it_through(self):
        env, dest, local = self.plant()
        with mock.patch.dict(os.environ, env), mock.patch.object(precheck, 'read_state', return_value=dict(self.ST)):
            res = report.make_and_send(dest, local / 'Diagnostics', send_it=False, gpus=[], installing=True)
        self.assertIn('Report made while the install was running (step build)', res['summary'])
        with zipfile.ZipFile(res['path']) as z: system = z.read('system.txt').decode('utf-8')
        self.assertIn('Report made while the install was running (step build)', system)


if __name__ == '__main__':
    unittest.main()
