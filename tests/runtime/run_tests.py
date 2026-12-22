"""Build and run the runtime (kit/source/runtime) unit and stress tests.

    py -3.13 tests/runtime/run_tests.py [--out DIR] [--no-asan] [--stress] [--repeat N] [--only NAME ...]

Builds xbox_kernel.lib and platform.lib from kit/source/runtime with CMake + Ninja (MSVC AddressSanitizer on by
default), then compiles each test in this folder against them. A test is one C file that #includes the runtime
sources it inspects (see rt_test.h). Every test runs in DIR with TEMP pointed into DIR; no window opens.

  default     the unit tests (sync, file, heap, pb, audio_check), once each: the gate's quick profile
  --stress    also the stress harness (threads hammering handles, events, DPCs, timers, stacks, the heap),
              plus --repeat rounds of the unit tests: the gate's task profile
  --repeat N  run each unit test N times (races show up as an occasional failure)

Needs Visual Studio (or Build Tools) with the C++ x64 workload, which brings CMake and Ninja.
Exit code 0 when everything builds and passes.
"""
import argparse, os, shutil, subprocess, sys, tempfile, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
RT = REPO / 'kit' / 'source' / 'runtime'
NOWIN = 0x08000000

UNIT = ['sync_test', 'file_test', 'heap_test', 'pb_test', 'audio_check_test']
STRESS = ['stress_test']
LIBS = ('kernel32.lib user32.lib bcrypt.lib d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib ole32.lib winmm.lib '
        'shell32.lib advapi32.lib')
# Per-test environment: heap_test runs twice, with the heap's reclaim mode off and on;
# pb_test runs with the bulk pushbuffer paths on (the default) and off.
# sync_test and file_test also run with the switches MechAssault 2 turns on (configure_pc).
VARIANTS = {'heap_test': [{}, {'RECOMP_HEAP_RECLAIM': '1'}],
            'sync_test': [{}, {'RECOMP_TITLE_KEVENTS': '1'}],
            'file_test': [{}, {'RECOMP_ASYNC_IO': '1'}],
            'pb_test': [{}, {'RECOMP_PB_BULK': '0', 'RECOMP_PB_BULK_UPLOADS': '0'}]}


def vcvars_env():
    vswhere = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / \
        'Microsoft Visual Studio' / 'Installer' / 'vswhere.exe'
    path = subprocess.run([str(vswhere), '-latest', '-products', '*', '-requires',
                           'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'],
                          capture_output=True, text=True, creationflags=NOWIN).stdout.strip()
    bat = Path(path) / 'VC' / 'Auxiliary' / 'Build' / 'vcvars64.bat'
    if not bat.is_file():
        raise SystemExit('no Visual Studio C++ x64 tools found')
    r = subprocess.run('call "%s" >nul && set' % bat, shell=True, capture_output=True, text=True,
                       errors='replace', creationflags=NOWIN)
    env = {}
    for line in r.stdout.splitlines():
        k, sep, v = line.partition('=')
        if sep:
            env[k] = v
    if 'VCToolsInstallDir' not in env:
        raise SystemExit('vcvars64.bat did not set up the environment')
    # CMake and Ninja ship with Visual Studio; vcvars normally puts them on PATH already.
    cm = Path(path) / 'Common7' / 'IDE' / 'CommonExtensions' / 'Microsoft' / 'CMake'
    env['PATH'] = os.pathsep.join([env.get('PATH', ''), str(cm / 'CMake' / 'bin'), str(cm / 'Ninja')])
    return env


def run(cmd, env, cwd, timeout=900):
    # CreateProcess looks the program up on this process's PATH, not env's.
    cmd = [shutil.which(cmd[0], path=env.get('PATH')) or cmd[0]] + cmd[1:]
    return subprocess.run(cmd, env=env, cwd=cwd, capture_output=True, text=True, errors='replace',
                          stdin=subprocess.DEVNULL, creationflags=NOWIN, timeout=timeout)


def build_runtime(env, out, asan):
    bdir = out / ('rt-asan' if asan else 'rt')
    flags = '/Zi' + (' /fsanitize=address' if asan else '')
    if not (bdir / 'build.ninja').is_file():
        r = run(['cmake', '-S', str(RT), '-B', str(bdir), '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=RelWithDebInfo',
                 '-DCMAKE_C_FLAGS=' + flags, '-DCMAKE_CXX_FLAGS=' + flags + ' /EHsc'], env, out)
        if r.returncode:
            print('BUILD FAIL runtime (cmake)\n' + (r.stdout + r.stderr)[-3000:])
            return None
    r = run(['ninja', '-C', str(bdir), 'xbox_kernel', 'platform'], env, out)
    if r.returncode:
        print('BUILD FAIL runtime\n' + (r.stdout + r.stderr)[-3000:])
        return None
    return [bdir / 'src' / 'kernel' / 'xbox_kernel.lib', bdir / 'src' / 'platform' / 'platform.lib']


def build_test(env, out, name, libs, asan):
    exe = out / (name + '.exe')
    obj = out / 'obj' / name
    obj.mkdir(parents=True, exist_ok=True)
    cmd = ['cl', '/nologo', '/MD', '/std:c11', '/Zi', '/Od', '/W1', '/DWIN32_LEAN_AND_MEAN', '/DNOMINMAX',
           '/D_CRT_SECURE_NO_WARNINGS', '/I', str(RT / 'src'), '/I', str(RT / 'src' / 'kernel'), '/I', str(HERE),
           '/Fo%s\\' % obj, '/Fd%s\\' % obj, '/Fe%s' % exe, str(HERE / (name + '.c')), str(HERE / 'rt_stubs.c')]
    if asan:
        cmd.insert(5, '/fsanitize=address')
    cmd += ['/link', '/INCREMENTAL:NO'] + [str(p) for p in libs] + LIBS.split()
    r = run(cmd, env, out)
    if r.returncode:
        print('BUILD FAIL %s\n%s' % (name, (r.stdout + r.stderr)[-3000:]))
        return None
    return exe


def run_test(env, out, exe, label, extra_env, args, timeout):
    e = dict(env, TEMP=str(out), TMP=str(out), RT_TEST_DIR=str(out), **extra_env)
    # Report leaks and errors but do not stop at the first container-overflow false positive from
    # uninstrumented system DLLs.
    e.setdefault('ASAN_OPTIONS', 'detect_container_overflow=0:halt_on_error=1')
    t0 = time.time()
    try:
        r = run([str(exe)] + args, e, out, timeout=timeout)
    except subprocess.TimeoutExpired:
        print('FAIL %s  (timed out after %d s)' % (label, timeout))
        return False
    text = r.stdout + r.stderr
    lines = text.strip().splitlines()
    summary = next((l for l in reversed(lines) if 'checks,' in l), lines[-1] if lines else '')
    ok = r.returncode == 0
    print('%s %s  %s  (%.1f s)' % ('PASS' if ok else 'FAIL', label, summary[:160], time.time() - t0))
    if not ok:
        shown = 0
        for line in lines:
            if line.startswith('FAIL') or 'ERROR: AddressSanitizer' in line or line.startswith('SUMMARY'):
                print('    ' + line[:240])
                shown += 1
                if shown > 40:
                    break
        if 'AddressSanitizer' in text:
            log = out / (label.replace(' ', '_').replace('=', '-') + '.asan.txt')
            log.write_text(text, encoding='utf-8', errors='replace')
            print('    full report: %s' % log)
        if not shown:
            print('    exit code 0x%08X; last output:' % (r.returncode & 0xFFFFFFFF))
            for line in lines[-15:]:
                print('    ' + line[:240])
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=str(Path(tempfile.gettempdir()) / 'ma2-runtime-tests'))
    ap.add_argument('--no-asan', action='store_true')
    ap.add_argument('--stress', action='store_true')
    ap.add_argument('--repeat', type=int, default=0, help='unit test rounds (default 1, or 5 with --stress)')
    ap.add_argument('--iters', type=int, default=0, help='stress iterations (default: the harness default)')
    ap.add_argument('--only', nargs='*', default=None)
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    asan = not a.no_asan
    env = vcvars_env()
    libs = build_runtime(env, out, asan)
    if not libs:
        return 1
    names = UNIT + (STRESS if a.stress else [])
    if a.only:
        names = [n for n in names if n in a.only] or a.only
    repeat = a.repeat or (5 if a.stress else 1)
    results = []
    for name in names:
        exe = build_test(env, out, name, libs, asan)
        if not exe:
            results.append(False)
            continue
        if name in STRESS:
            args = ['--iters', str(a.iters)] if a.iters else []
            results.append(run_test(env, out, exe, name, {}, args, 1800))
            continue
        for variant in VARIANTS.get(name, [{}]):
            label = name + ''.join(' %s=%s' % kv for kv in variant.items())
            for i in range(repeat):
                ok = run_test(env, out, exe, label + (' #%d' % (i + 1) if repeat > 1 else ''), variant, [], 600)
                results.append(ok)
                if not ok:
                    break
    print('%d of %d runs passed' % (sum(results), len(results)))
    return 0 if results and all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
