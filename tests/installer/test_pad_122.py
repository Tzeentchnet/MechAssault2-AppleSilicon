"""1.2.2 controllers (report MA2-PUHRR7): SDL3 for pads XInput does not see, the Button prompts setting, PlayStation names.

- SDL3.dll is pinned (archive and file SHA-256, official libsdl-org release), fetched into kit/defaults/SDL3, packed, and placed
  beside the game by the installer; its zlib notice ships in Licenses.
- The game loads it at run time (no import library), XInput slots 0-3 stay XInput's, and the game falls back to XInput alone.
- The Controller page has the Button prompts row, saved as [Input] ButtonPrompts; pc_prompt_style() has the agreed signature.
- tests/game/prompts_style_test.cpp (MSVC, when found): PlayStation names, and keyboard and Xbox prompts the same as 1.2.1.
"""
import json, os, re, subprocess, sys, tempfile, unittest
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (never the real %LOCALAPPDATA%\MechAssault2; first)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
KIT = REPO / 'kit'
SRC = KIT / 'source' / 'game' / 'src'
RT = KIT / 'source' / 'runtime' / 'src'
sys.path.insert(0, str(HERE))
from test_update_notice import vcvars, NO_WINDOW            # noqa: E402

RELEASE_121 = 'e8fc855'   # the published 1.2.1 (its pc_prompts.cpp is the no-regression reference)


def read(p):
    return Path(p).read_text(encoding='utf-8', errors='replace')


class Pinned(unittest.TestCase):
    def test_lock(self):
        spec = json.loads(read(REPO / 'tools' / 'deps.lock.json'))['sdl3']
        self.assertEqual(spec['dest'], 'kit/defaults/SDL3')
        self.assertTrue(all(u.startswith('https://github.com/libsdl-org/SDL/releases/download/release-') for u in spec['urls']))
        self.assertRegex(spec['archive_sha256'], r'^[0-9a-f]{64}$')
        self.assertIn('SDL3.dll', spec['files'])
        self.assertTrue(all(re.match(r'^[0-9a-f]{64}$', h) for h in spec['files'].values()))
        self.assertEqual(spec['licence'], 'Zlib')

    def test_not_in_git_but_packed(self):
        self.assertIn('kit/defaults/SDL3/', read(REPO / '.gitignore'))
        br = read(REPO / 'tools' / 'build_release.py')
        self.assertIn("'kit/defaults/SDL3/'", br)
        self.assertIn("for dep in ('capstone', 'sdl3')", br)
        sys.path.insert(0, str(REPO / 'installer-exe'))
        try:
            import pack_installer
        finally:
            sys.path.pop(0)
        self.assertIn('defaults', pack_installer.KIT_DIRS)

    def test_kit_copy_matches_the_lock(self):
        if not (KIT / 'defaults' / 'SDL3' / 'SDL3.dll').is_file():
            self.skipTest('SDL3.dll not fetched (python tools/fetch_deps.py --only sdl3)')
        r = subprocess.run([sys.executable, str(REPO / 'tools' / 'fetch_deps.py'), '--verify', '--only', 'sdl3'], capture_output=True,
                           text=True, creationflags=NO_WINDOW, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_installer_places_it(self):
        sys.path.insert(0, str(KIT / 'installer'))
        try:
            import install
        finally:
            sys.path.pop(0)
        self.assertEqual(install.SDL3_DLL, 'SDL3.dll')
        src = read(KIT / 'installer' / 'install.py')
        self.assertIn("sdl = KIT / 'defaults' / 'SDL3' / SDL3_DLL", src)
        self.assertIn('self.place(sdl, self.dest / SDL3_DLL)', src)
        with tempfile.TemporaryDirectory() as d:                        # the manifest takes it like any DLL beside the game
            (Path(d) / 'SDL3.dll').write_bytes(b'x')
            (Path(d) / 'MechAssault 2.exe').write_bytes(b'x')
            self.assertIn('SDL3.dll', install.manifest_files(d))

    def test_notices(self):
        lic = read(KIT / 'defaults' / 'Licenses' / 'SDL3-LICENSE.txt')
        self.assertIn('Sam Lantinga', lic)
        self.assertIn('SDL 3.4.20', read(REPO / 'THIRD-PARTY-NOTICES.md'))
        self.assertIn('SDL3-LICENSE.txt', read(KIT / 'defaults' / 'Licenses' / 'THIRD-PARTY.txt'))


class Runtime(unittest.TestCase):
    def test_loaded_at_run_time_from_the_game_folder(self):
        src = read(RT / 'input' / 'sdl_pads.c')
        self.assertIn('LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)', src)
        self.assertIn('GetModuleFileNameW(NULL', src)
        self.assertIn('pc_switch("RECOMP_SDL_PADS", "Input", "SdlPads", 1)', src)
        self.assertNotRegex(src, r'#pragma\s+comment\s*\(\s*lib\s*,\s*"SDL')
        cmake = read(RT / 'input' / 'CMakeLists.txt')
        self.assertNotIn('SDL3::', cmake)
        self.assertNotIn('SDL3.lib', cmake)

    def test_xinput_keeps_slots_0_to_3(self):
        dev = read(RT / 'input' / 'xinput_device.c')
        self.assertIn('#define XI_XINPUT_SLOTS 4', dev)
        for fn, call in (('xi_get', 'sdlp_get_state'), ('xi_set', 'sdlp_set_state'), ('xi_caps', 'sdlp_get_caps')):
            body = dev[dev.index('%s(DWORD slot' % fn):][:400]
            self.assertIn('if (slot >= XI_XINPUT_SLOTS) return %s(slot - XI_XINPUT_SLOTS' % call, body)
            self.assertIn('if (xs_enabled())', body)
        self.assertIn('XInputGetState(slot, state)', dev)

    def test_xinput_pads_are_left_to_xinput(self):
        src = read(RT / 'input' / 'sdl_pads.c')
        for hint in ('SDL_HINT_XINPUT_ENABLED, "0"', 'SDL_HINT_JOYSTICK_RAWINPUT, "0"', 'SDL_HINT_JOYSTICK_WGI, "0"',
                     'SDL_HINT_JOYSTICK_GAMEINPUT, "0"', 'SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0"'):
            self.assertIn(hint, src)
        self.assertIn("p[2] == '_'", src)                              # "IG_" in the device path: an XInput device

    def test_split_route_takes_eight_slots(self):
        self.assertIn('#define SPLIT_HOST_SLOTS 8', read(RT / 'input' / 'split_route.h'))


class Prompts(unittest.TestCase):
    def test_signature(self):
        h = read(SRC / 'pc_prompt_style.h')
        self.assertIn('int pc_prompt_style(int player);', h)
        self.assertIn('PC_PROMPTS_KEYBOARD = 0, PC_PROMPTS_XBOX = 1, PC_PROMPTS_PLAYSTATION = 2', h)
        self.assertIn('src/pc_prompt_style.c', read(KIT / 'source' / 'game' / 'CMakeLists.txt'))

    def test_setting_saved_and_defaulted(self):
        self.assertIn('pc_setting(ini, "Input", "ButtonPrompts", "RECOMP_BUTTON_PROMPTS", 0, 0, 2, FALSE);', read(SRC / 'main.c'))
        ns = read(SRC / 'pc_native_settings.cpp')
        self.assertIn('write_int("Input","ButtonPrompts",pc_setting_get(PC_BUTTON_PROMPTS,0));', ns)
        self.assertIn('lv(MA2_T_PROMPTS_ROW,', ns)                      # the row's words come from the language table (1.2.2)
        self.assertIn('page==4?5:10', ns)                               # the Controller page has five rows now
        self.assertIn('ButtonPrompts=0', read(KIT / 'defaults' / 'pc_settings.ini'))

    def test_unit_test(self):
        bat = vcvars()
        if not bat:
            self.skipTest('MSVC x64 tools not found')
        old = subprocess.run(['git', 'show', '%s:kit/source/game/src/pc_prompts.cpp' % RELEASE_121], cwd=REPO, capture_output=True,
                             creationflags=NO_WINDOW)
        with tempfile.TemporaryDirectory() as out:
            new_exe, old_exe = Path(out) / 'new.exe', Path(out) / 'old.exe'
            cl = 'cl /nologo /EHsc /W3 /utf-8 /I kit\\source\\game\\src /I kit\\source\\runtime\\src %s tests\\game\\prompts_style_test.cpp /Fo"%s\\\\" /Fe"%s" user32.lib\r\n'
            lang = 'kit\\source\\game\\src\\pc_lang.cpp kit\\source\\game\\src\\pc_prompts_lang.cpp'   # 1.2.2 languages
            lines = '@echo off\r\ncall "%s" >nul || exit /b 9\r\n' % bat + cl % (lang, out, new_exe)
            if old.returncode == 0:
                ref = Path(out) / 'pc_prompts_121.cpp'
                ref.write_bytes(old.stdout)
                lines += cl % ('/DPROMPTS_SOURCE=%s' % ref.as_posix(), out, old_exe)
            script = Path(out) / 'build.cmd'
            script.write_text(lines, encoding='ascii')
            r = subprocess.run(['cmd', '/d', '/c', str(script)], cwd=REPO, capture_output=True, text=True, creationflags=NO_WINDOW, timeout=600)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-2000:])
            r = subprocess.run([str(new_exe)], capture_output=True, text=True, creationflags=NO_WINDOW, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:])
            self.assertRegex(r.stdout, r'prompts_style_test: \d+ checks, 0 failed')
            if old.returncode != 0:
                self.skipTest('1.2.1 (%s) is not in this clone: no comparison' % RELEASE_121)
            o = subprocess.run([str(old_exe)], capture_output=True, text=True, creationflags=NO_WINDOW, timeout=60)
            pick = lambda t: [l for l in t.splitlines() if re.match(r'LINE [01] ', l)]
            self.assertTrue(pick(r.stdout))
            self.assertEqual(pick(o.stdout), pick(r.stdout), 'keyboard and Xbox prompts must read as in 1.2.1')


if __name__ == '__main__':
    unittest.main(verbosity=2)
