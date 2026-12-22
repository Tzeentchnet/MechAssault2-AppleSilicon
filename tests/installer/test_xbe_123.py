"""1.2.3 (report GORMM4): "These files from your disc image are damaged: default.xbe" for two different images.
The extract step's disc check (verify_disc_files, data/disc-manifest.json: size + SHA-256 of every file on the supported disc)
named default.xbe only: same size, other bytes; ma2.xbe (checked first) and every data file matched. default.xbe is the disc's
launcher; the PC version never runs it (it runs ma2.xbe). Now, when the only files that differ are such programs (every .xbe but
ma2.xbe) with a readable XBE header, the install goes on, and the log says what the program is from its certificate (title ID,
title, region, version, disc, allowed media): a modified copy, another edition, or another program. Anything else is still
"damaged" as before. The disc step logs ma2.xbe's certificate fields when it refuses an image, so a report says which edition it is.
All XBE headers here are synthetic (made-up values); nothing comes from a disc.
Run with Python 3.13:  python -B -m unittest test_xbe_123
"""
import hashlib, os, shutil, struct, sys, tempfile, unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)

KIT = HERE.parents[1] / 'kit'
sys.path.insert(0, str(KIT / 'installer'))
sys.path.insert(0, str(KIT / 'toolkit' / 'tools' / 'xiso'))
import precheck, install                                                     # noqa: E402
from test_xdvdfs import _build_image                                         # noqa: E402

TEST_BASE = Path(os.environ.get('MA2_TEST_BASE') or HERE.parents[1] / 'tests' / 'tmp') / 'xbe123'

TITLE = 0x4D53006B          # the title ID precheck already holds (SUPPORTED_TITLE_ID)


def xbe(title=TITLE, name='Test Title', region=7, version=6, disc=0, media=0x202, body=b'', size=0x1000):
    """A synthetic XBE: the image header and a certificate at +0x184, nothing else (made-up values)."""
    h = bytearray(max(size, 0x400))
    h[0:4] = b'XBEH'
    struct.pack_into('<I', h, 0x104, 0x10000); struct.pack_into('<I', h, 0x118, 0x10000 + 0x184)
    c = 0x184
    struct.pack_into('<I', h, c, 0x1EC); struct.pack_into('<I', h, c + 0x08, title)
    n = name.encode('utf-16-le')[:80]; h[c + 0x0C:c + 0x0C + len(n)] = n
    struct.pack_into('<II', h, c + 0x9C, media, region); struct.pack_into('<II', h, c + 0xA8, disc, version)
    h[c + 0xB0:c + 0xC0] = b'\x5A' * 16                                       # a key field: must never be read
    h[0x400:0x400 + len(body)] = body
    return bytes(h)


class Certificate(unittest.TestCase):
    def test_fields(self):
        d = precheck.xbe_details(xbe(title=0x12345678, name='Demo Thing', region=4, version=3, disc=1, media=0x80000003))
        self.assertEqual(d, {'title_id': 0x12345678, 'title': 'Demo Thing', 'media': 0x80000003, 'region': 4, 'disc': 1, 'version': 3})
        line = precheck.describe_xbe(d)
        self.assertEqual(line, 'title ID 12345678 "Demo Thing", region 00000004 (rest of world), version 3, disc 1, allowed media 80000003')
        self.assertNotIn('5A5A', line.upper())
        self.assertEqual(precheck.xbe_region_words(7), 'North America, Japan, rest of world')
        self.assertEqual(precheck.xbe_region_words(0), 'none')
        self.assertEqual(precheck.describe_xbe(None), 'no readable XBE header')

    def test_not_an_xbe(self):
        self.assertIsNone(precheck.xbe_details(b'\0' * 0x1000))                  # zeroed (a bad read)
        self.assertIsNone(precheck.xbe_details(b'XBEH'))                         # cut short
        bad = bytearray(xbe()); struct.pack_into('<I', bad, 0x118, 0x10000 + 0xFF0)   # certificate past the header read
        self.assertIsNone(precheck.xbe_details(bytes(bad)))
        self.assertIsNone(precheck.xbe_details(None))

    def test_cases(self):
        self.assertEqual(precheck.xbe_case(precheck.xbe_details(xbe(body=b'patched'))), 'modified')
        self.assertEqual(precheck.xbe_case(precheck.xbe_details(xbe(region=4))), 'other_edition')        # PAL-style region
        self.assertEqual(precheck.xbe_case(precheck.xbe_details(xbe(region=2))), 'other_edition')        # Japan only
        self.assertEqual(precheck.xbe_case(precheck.xbe_details(xbe(version=7))), 'other_edition')       # a later reprint
        self.assertEqual(precheck.xbe_case(precheck.xbe_details(xbe(title=0x11112222))), 'other_title')
        self.assertIsNone(precheck.xbe_case(None))

    def test_judge_records_the_certificate(self):
        data = xbe(region=4); rel = {'xbe': 'ma2.xbe', 'xbe_sha256': '0' * 64}
        r = precheck._judge_xbe(data, rel, {}, 'ok')
        self.assertEqual(r.code, 'wrong_version'); self.assertEqual(r.info['xbe']['region'], 4)
        r = precheck._judge_xbe(data, dict(rel, xbe_sha256=hashlib.sha256(data).hexdigest()), {}, 'ok')
        self.assertTrue(r.ok); self.assertNotIn('xbe', r.info)                  # the supported file: nothing extra


class WizardLog(unittest.TestCase):
    def test_refused_image_names_its_edition(self):
        import contextlib, io, types, gui
        res = precheck._judge_xbe(xbe(region=4, version=2), {'xbe': 'ma2.xbe', 'xbe_sha256': '0' * 64}, {}, 'ok')
        fake = types.SimpleNamespace(disc_token=1, render=lambda: None)
        out = io.StringIO()
        with contextlib.redirect_stdout(out): gui.App.disc_checked(fake, 1, res)
        self.assertEqual(out.getvalue(), 'ui: disc image refused (wrong_version): ma2.xbe title ID 4D53006B "Test Title", region 00000004 '
                         '(rest of world), version 2, disc 0, allowed media 00000202\n')
        self.assertIs(fake.image, res)
        out = io.StringIO()
        with contextlib.redirect_stdout(out): gui.App.disc_checked(fake, 1, precheck.ImageResult(False, 'missing', 'x'))
        self.assertEqual(out.getvalue(), '')


class DiscFiles(unittest.TestCase):
    """verify_disc_files on a synthetic disc: data files, ma2.xbe and two programs the PC version does not run."""
    def setUp(self):
        shutil.rmtree(TEST_BASE, ignore_errors=True)
        self.d = TEST_BASE / ('inst-%d' % os.getpid()); self.gf = self.d / 'game_files'
        try: (self.gf / 'Demo').mkdir(parents=True)
        except OSError as e: self.skipTest('cannot create %s (%s); set MA2_TEST_BASE' % (self.d, e))
        self.files = {'a.mgf': b'alpha' * 1000, 'Audio/b.xwb': b'beta' * 500, 'ma2.xbe': xbe(name='Game', body=b'game code'),
                      'default.xbe': xbe(name='Game', body=b'launcher'), 'Demo/cdx.xbe': xbe(name='Demos', body=b'demos')}
        for rel, data in self.files.items():
            (self.gf / rel).parent.mkdir(parents=True, exist_ok=True); (self.gf / rel).write_bytes(data)
        self.manifest = {rel: [len(data), hashlib.sha256(data).hexdigest()] for rel, data in self.files.items()}
        self.logs = []; self.inst = install.Installer(None, self.d, log=self.logs.append)

    def tearDown(self):
        shutil.rmtree(TEST_BASE, ignore_errors=True)

    def text(self):
        return '\n'.join(self.logs)

    def test_all_match_as_before(self):
        self.inst.verify_disc_files(self.manifest)
        self.assertIn('all 5 disc files match', self.text()); self.assertNotIn('differs', self.text())

    def test_modified_launcher_goes_on(self):
        """The report's case: default.xbe same size, other bytes, the same certificate."""
        (self.gf / 'default.xbe').write_bytes(xbe(name='Game', body=b'launcheR'))
        self.inst.verify_disc_files(self.manifest)                             # no Stop
        t = self.text()
        self.assertIn('default.xbe: title ID 4D53006B "Game", region 00000007 (North America, Japan, rest of world), version 6, '
                      'disc 0, allowed media 00000202, 4096 bytes', t)
        self.assertIn('default.xbe differs from the supported disc: a modified copy (same title, region and version as the supported disc).', t)
        self.assertIn('The PC version does not use default.xbe. ma2.xbe and the other 3 disc files match the supported disc, so the install goes on.', t)
        self.assertNotIn('damaged', t)
        self.assertTrue(any('disc: default.xbe: title ID 4D53006B' in e for e in self.inst.state.get('events', [])))   # -> system.txt

    def test_extra_files_are_named(self):
        (self.gf / 'default.xbe').write_bytes(xbe(name='Game', body=b'launcheR'))
        (self.gf / 'added.xbe').write_bytes(b'x'); (self.gf / 'texture_packs' / '2x').mkdir(parents=True)
        (self.gf / 'texture_packs' / '2x' / 'index.json').write_text('{}')
        self.inst.verify_disc_files(self.manifest)
        self.assertIn('  files that are not on the supported disc: added.xbe', self.logs)    # the whole line: no texture_packs
        self.logs.clear()
        (self.gf / 'default.xbe').write_bytes(self.files['default.xbe'])
        self.inst.verify_disc_files(self.manifest)                             # all match: no listing (an update's folder has extras)
        self.assertNotIn('not on the supported disc', self.text())

    def test_other_edition_launcher_goes_on(self):
        (self.gf / 'default.xbe').write_bytes(xbe(name='Game', region=4, version=2, size=0x2000))   # another size too
        self.inst.verify_disc_files(self.manifest)
        t = self.text()
        self.assertIn('region 00000004 (rest of world), version 2', t)
        self.assertIn('default.xbe differs from the supported disc: from another edition of the disc (a different region or version), or modified.', t)
        self.assertIn('so the install goes on', t)

    def test_other_program_and_two_files(self):
        (self.gf / 'default.xbe').write_bytes(xbe(title=0x0BAD0001, name='Loader', body=b'launcher'))
        (self.gf / 'Demo' / 'cdx.xbe').write_bytes(xbe(name='Demos', body=b'demoS'))
        self.inst.verify_disc_files(self.manifest)
        t = self.text()
        self.assertIn('default.xbe differs from the supported disc: a different program, not the one from the MechAssault 2 disc.', t)
        self.assertIn('Demo/cdx.xbe differs from the supported disc: a modified copy', t)
        self.assertIn('The PC version does not use Demo/cdx.xbe, default.xbe. ma2.xbe and the other 2 disc files match', t)

    def stops_damaged(self, *names):
        with self.assertRaises(install.Stop) as e: self.inst.verify_disc_files(self.manifest)
        self.assertEqual(e.exception.kind, 'disc'); self.assertIn('Dump the disc again', str(e.exception))
        for n in names: self.assertIn(n, str(e.exception))
        self.assertNotIn('goes on', self.text())
        return str(e.exception)

    def test_garbage_launcher_is_damage(self):
        (self.gf / 'default.xbe').write_bytes(b'\0' * 4096)                   # zeroed sectors: a bad read
        self.stops_damaged('default.xbe')
        self.assertIn('default.xbe: no readable XBE header, 4096 bytes', self.text())

    def test_missing_launcher_is_damage(self):
        (self.gf / 'default.xbe').unlink()
        self.stops_damaged('default.xbe'); self.assertIn('default.xbe: missing', self.text())

    def test_data_file_too_is_damage(self):
        (self.gf / 'default.xbe').write_bytes(xbe(name='Game', body=b'launcheR'))
        (self.gf / 'a.mgf').write_bytes(b'alphA' * 1000)
        msg = self.stops_damaged('a.mgf', 'default.xbe')
        self.assertTrue(msg.startswith('These files from your disc image are damaged:'))
        self.assertIn('default.xbe: title ID 4D53006B', self.text())           # still recorded for the report

    def test_game_program_is_never_waved_through(self):
        (self.gf / 'ma2.xbe').write_bytes(xbe(name='Game', body=b'game codE'))
        self.stops_damaged('ma2.xbe')

    def test_a_failing_helper_keeps_the_old_verdict(self):
        (self.gf / 'default.xbe').write_bytes(xbe(name='Game', body=b'launcheR'))
        real = precheck.xbe_details
        precheck.xbe_details = lambda head: (_ for _ in ()).throw(RuntimeError('boom'))
        try:
            self.stops_damaged('default.xbe')
        finally:
            precheck.xbe_details = real
        self.assertIn('(could not check the differing files: boom)', self.text())


class EndToEnd(unittest.TestCase):
    """A fake disc image (synthetic files) whose default.xbe has a changed certificate: disc() and extract() with the real
    tools.xiso unpack, against a manifest made from the unchanged files."""
    def setUp(self):
        shutil.rmtree(TEST_BASE, ignore_errors=True)
        try: TEST_BASE.mkdir(parents=True)
        except OSError as e: self.skipTest('cannot create %s (%s); set MA2_TEST_BASE' % (TEST_BASE, e))
        self.game = xbe(name='Game', body=b'game code')
        self.ref = {'ma2.xbe': self.game, 'default.xbe': xbe(name='Game', body=b'launcher'), 'a.mgf': b'alpha' * 3000,
                    'b.xwb': b'beta' * 700}
        self.manifest = {rel: [len(data), hashlib.sha256(data).hexdigest()] for rel, data in self.ref.items()}
        self.saved = dict(install.RELEASE)
        install.RELEASE.update({'xbe': 'ma2.xbe', 'xbe_sha256': hashlib.sha256(self.game).hexdigest(), 'xbe_bytes': len(self.game)})

    def tearDown(self):
        install.RELEASE.clear(); install.RELEASE.update(self.saved)
        shutil.rmtree(TEST_BASE, ignore_errors=True)

    def run_install(self, name, files):
        img = TEST_BASE / (name + '.iso'); img.write_bytes(_build_image(files=tuple(files.items())))
        logs = []; inst = install.Installer(img, TEST_BASE / name, log=logs.append)
        inst.work.mkdir(parents=True)
        real = inst.verify_disc_files
        inst.verify_disc_files = lambda manifest=None: real(self.manifest)
        try:
            inst.disc(); inst.extract()
            return inst, logs, None
        except install.Stop as e:
            return inst, logs, e

    def test_changed_certificate(self):
        for region, version, case in ((7, 6, 'a modified copy'), (4, 6, 'from another edition'), (7, 9, 'from another edition')):
            files = dict(self.ref, **{'default.xbe': xbe(name='Game', region=region, version=version, body=b'launcheR')})
            inst, logs, stop = self.run_install('r%dv%d' % (region, version), files)
            t = '\n'.join(logs)
            self.assertIsNone(stop, t)
            self.assertIn('default.xbe differs from the supported disc: ' + case, t)
            self.assertIn('region %08X' % region, t); self.assertIn('version %d,' % version, t)
            self.assertIn('so the install goes on', t)
            self.assertEqual((inst.dest / 'game_files' / 'a.mgf').read_bytes(), self.ref['a.mgf'])

    def test_unchanged_image(self):
        inst, logs, stop = self.run_install('same', self.ref)
        self.assertIsNone(stop); self.assertIn('all 4 disc files match the supported disc.', '\n'.join(logs))

    def test_damaged_data_still_stops(self):
        inst, logs, stop = self.run_install('dmg', dict(self.ref, **{'b.xwb': b'beta' * 699 + b'\0\0\0\0'}))
        self.assertIsNotNone(stop); self.assertEqual(stop.kind, 'disc'); self.assertIn('damaged: b.xwb.', str(stop))

    def test_other_edition_game_program_logs_its_fields(self):
        files = dict(self.ref, **{'ma2.xbe': xbe(name='Game', region=4, body=b'game code')})
        inst, logs, stop = self.run_install('pal', files)
        self.assertIsNotNone(stop); self.assertIn('different region or version', str(stop))
        self.assertIn('ma2.xbe: title ID 4D53006B "Game", region 00000004 (rest of world), version 6', '\n'.join(logs))
        self.assertTrue(any('disc: ma2.xbe: title ID' in e for e in inst.state.get('events', [])))


if __name__ == '__main__':
    unittest.main()
