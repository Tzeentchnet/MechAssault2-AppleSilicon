"""Build and run the game-layer C unit tests against the kit sources (no window, nothing outside the out folder).

    py -3.13 tests/game/run_tests.py [--out DIR]

Needs Visual Studio (or Build Tools) with the C++ x64 workload. Each test is compiled with the include paths of
kit/source/game/src and kit/source/runtime/src (and DIR, for slices), then run in DIR with TEMP pointed into DIR.
Exit code 0 when every test builds and passes.

A test whose code lives inside a large translation unit (kernel_bridge.c, kernel_thunks.c) takes a slice: the named
top-level functions and #defines are copied out of the shipped file into DIR/<test>_slice.inc, each behind a #line
directive, and the test #includes that file. A name that is not found fails the build, so a rename cannot silently
leave a test checking nothing.
"""
import argparse, os, re, subprocess, sys, tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
GAME = REPO / 'kit' / 'source' / 'game' / 'src'
RT = REPO / 'kit' / 'source' / 'runtime' / 'src'
NOWIN = 0x08000000
SDLP = RT / 'input' / 'sdl_pads.c'      # 1.2.2: xinput_device.c also reads SDL3 pads; without SDL3.dll beside the test it finds none
TESTS = {
    'ft_rt_test': ([RT / 'platform' / 'pc_frontend.c', GAME / 'pc_storage.c', SDLP],
                   'xinput.lib user32.lib gdi32.lib shell32.lib ole32.lib', '/O1'),
    'prune_dumps_test': ([], 'user32.lib', ''),
    # 1.2.4: UTF-8 host paths; linked with the game's app.manifest (activeCodePage UTF-8), as the game is
    'pc_path_test': ([GAME / 'pc_storage.c'], 'user32.lib shell32.lib ole32.lib', '/O1',
                     '/MANIFEST:EMBED "/MANIFESTINPUT:%s"' % (GAME / 'app.manifest')),
    'log_async_test': ([], 'user32.lib', ''),   # 1.2.4: the log thread (stall-124)
    'xinput_slot_test': ([RT / 'platform' / 'pc_frontend.c', SDLP], 'xinput.lib user32.lib gdi32.lib', '/O1'),
    'translate_path_test': ([], 'user32.lib shell32.lib ole32.lib', '/O1'),   # static-fix: long paths fail instead of ending the process
    'save_atomic_test': ([], 'user32.lib', '/O1'),          # atomic saves in the Xbox file layer (kernel_file.c)
    'atomic_file_test': ([GAME / 'bots' / 'ma2_bot_nav.c'], 'user32.lib shell32.lib ole32.lib advapi32.lib', '/O1'),   # host files written whole (atomic_file.h, pc_settings.ini)
    # 12-04 rt-tests-2: hand-written runtime and game modules that had no test
    'log_redact_test': ([], 'user32.lib', '/O1', [(RT / 'kernel' / 'kernel_thunks.c',
                        ['log_replace', 'xbox_log_redactw', 'xbox_log_redact', 'xbox_log_path', 'xbox_log_pathw'])]),
    'gpu_recovery_test': ([], '', '/O1'),
    'frame_pacer_test': ([], 'winmm.lib', '/O1'),
    'projectile_guard_test': ([], '', '/O1'),   # 1.2.6: a projectile at a NaN position is deleted (report 194407)
    'ohci_tick_test': ([], '', '/O1'),
    'vblank_tick_test': ([], '', '/O1', [(RT / 'kernel' / 'kernel_bridge.c',
                         ['XBOX_NV2A_REG_BASE', 'NV2A_PMC_INTR_0', 'NV2A_PMC_INTR_PCRTC', 'NV2A_PCRTC_INTR_0',
                          'NV2A_PCRTC_INTR_VBLANK', 'NV2A_VECTOR', 'kernel_vblank_tick'])]),
    'xc_crypto_test': ([RT / 'kernel' / 'kernel_crypto.c'], '', '/O1'),
    'draw_distance_test': ([GAME / 'pc_draw_distance.c'], '', '/O1'),
    # 1.2.5: own dated log only when stderr is a file in our Logs folder (RecompLauncher), not for other redirects
    'own_log_test': ([], 'user32.lib', '/O1', [(GAME / 'main.c', ['stderr_in_own_logs'])]),
}


def _blank(text):
    """text with comments and string/char literals blanked (same length, newlines kept), for brace matching."""
    out, i, n = list(text), 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('//', i):
            j = text.find('\n', i); j = n if j < 0 else j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2); j = n if j < 0 else j + 2
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c and text[j] != '\n':
                j += 2 if text[j] == '\\' else 1
            j += 1
        else:
            i += 1; continue
        for k in range(i, min(j, n)):
            if out[k] != '\n': out[k] = ' '
        i = j
    return ''.join(out)


def make_slice(src, names):
    """The named top-level functions and #defines of src, in source order, each behind a #line directive."""
    text = src.read_text(encoding='utf-8', errors='replace').replace('\r\n', '\n')
    blank = _blank(text)
    starts = [0] + [m.end() for m in re.finditer('\n', text)]
    items = []
    for name in names:
        m = re.search(r'^#define[ \t]+%s\b.*$' % re.escape(name), text, re.M)
        if m:
            items.append((m.start(), m.end())); continue
        for m in re.finditer(r'^[A-Za-z_][^;\n]*\b%s[ \t]*\(' % re.escape(name), blank, re.M):
            brace = blank.find('{', m.end()); semi = blank.find(';', m.end())
            if brace < 0 or (0 <= semi < brace):
                continue                                                  # a prototype, not the definition
            depth, j = 0, brace
            while j < len(blank):
                depth += {'{': 1, '}': -1}.get(blank[j], 0)
                if depth == 0: break
                j += 1
            items.append((m.start(), j + 1)); break
        else:
            raise SystemExit('slice: %s not found in %s' % (name, src))
    body = []
    for a, b in sorted(items):
        line = sum(1 for s in starts if s <= a)
        body.append('#line %d "%s"\n%s\n' % (line, src.as_posix(), text[a:b]))
    return ''.join(body)


def vcvars():
    vswhere = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / \
        'Microsoft Visual Studio' / 'Installer' / 'vswhere.exe'
    path = subprocess.run([str(vswhere), '-latest', '-products', '*', '-requires',
                           'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'],
                          capture_output=True, text=True, creationflags=NOWIN).stdout.strip()
    bat = Path(path) / 'VC' / 'Auxiliary' / 'Build' / 'vcvars64.bat'
    if not bat.is_file():
        raise SystemExit('no Visual Studio C++ x64 tools found')
    return bat


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=str(Path(tempfile.gettempdir()) / 'ma2-game-tests'))
    ap.add_argument('--only', nargs='*', help='run only these tests')
    a = ap.parse_args()
    out = Path(a.out); out.mkdir(parents=True, exist_ok=True)
    bat = vcvars()
    # RECOMP_SDL_PADS=0: the SDL3 pad layer starts no thread (with no SDL3.dll that thread could still be printing
    # while a test process exits, an access violation in the CRT's shutdown); these tests are about XInput.
    env = dict(os.environ, TEMP=str(out), TMP=str(out), RECOMP_SDL_PADS='0')
    failed = []
    tests = {k: v for k, v in TESTS.items() if not a.only or k in a.only}
    for name, spec in tests.items():
        extra, libs, opt = spec[:3]
        link = [x for x in spec[3:] if isinstance(x, str)]       # extra /link options
        for slices in (x for x in spec[3:] if isinstance(x, list)):
            (out / (name + '_slice.inc')).write_text(''.join(make_slice(s, n) for s, n in slices), encoding='utf-8')
        src = [str(REPO / 'tests' / 'game' / (name + '.c'))] + [str(p) for p in extra]
        cl = 'cl /nologo %s /W3 /D_CRT_SECURE_NO_WARNINGS /I "%s" /I "%s" /I "%s" %s %s /Fo"%s\\\\" /Fe"%s"' % (
            opt, GAME, RT, out, ' '.join('"%s"' % s for s in src), libs, out, out / (name + '.exe'))
        if link:
            cl += ' /link ' + link[0]
        r = subprocess.run('call "%s" >nul && %s' % (bat, cl), shell=True, cwd=out, capture_output=True, text=True,
                           errors='replace', creationflags=NOWIN)
        if r.returncode:
            print('BUILD FAIL %s\n%s' % (name, (r.stdout + r.stderr)[-2000:])); failed.append(name); continue
        r = subprocess.run([str(out / (name + '.exe'))], cwd=out, env=env, capture_output=True, text=True,
                           errors='replace', stdin=subprocess.DEVNULL, creationflags=NOWIN, timeout=300)
        tail = (r.stdout + r.stderr).strip().splitlines()[-1:] or ['']
        print('%s %s  %s' % ('PASS' if r.returncode == 0 else 'FAIL', name, tail[0][:160]))
        if r.returncode:
            for line in (r.stdout + r.stderr).splitlines():
                if line.startswith('FAIL') or 'checks,' in line:
                    print('    ' + line[:200])
            failed.append(name)
    print('%d of %d passed' % (len(tests) - len(failed), len(tests)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
