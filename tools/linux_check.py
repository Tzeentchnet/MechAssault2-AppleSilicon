"""Linux compile check: build the runtime and the game layer with GCC on Linux and compare with a baseline.

    py -3.13 tools/linux_check.py [--lifted DIR] [--lifted-tus a.c,b.c] [--work DIR] [--distro NAME]
                                  [--json FILE] [--update-baseline] [--probe]

On Windows it runs itself again inside WSL (wsl.exe, no window); on Linux it runs directly. It needs cmake, ninja,
gcc, g++ and python3 on the Linux side.

What it does:
  1. Copies kit/source and tools/linux into a work folder (default ~/ma2-linux/check on the Linux side), configures
     tools/linux/CMakeLists.txt with Ninja and compiles every translation unit with -fsyntax-only, in parallel.
     Nothing is linked. A unit that stops only on the missing generated code (recomp/gen) counts as skipped.
  2. Counts the units that pass and fail, the errors, and groups the errors into causes.
  3. Counts the files under kit/source that include windows.h, d3d11*, dxgi*, xaudio2* or dsound.h directly
     (and the patches under kit/patches that add such an include to the generated code), outside the allowed
     places listed in the baseline (platform layer, renderer backend, Windows-only programs).
  4. Compares with tools/linux_baseline.json: it fails when the failing units, the errors or the include count
     rise. When one falls it passes and says to update the baseline (--update-baseline writes it).

--lifted DIR       the generated code folder (recomp/gen of an installed build); default: %MA2_LIFTED_DIR%.
                   Its headers are copied into the work folder, never into the repository. Without it, units that
                   need generated code are skipped, and the numbers are compared with the "default" baseline.
--lifted-tus LIST  generated units to compile too, with --lifted (default: recomp_0010.c,recomp_dispatch.c;
                   'all' compiles every generated unit, a one-off check rather than a gate).
--probe            exit 0 when the Linux side can run the check, else print why and exit 3.

Exit code: 0 pass, 1 a count rose (or the build could not be configured), 3 the Linux side is not available.
"""
import argparse, concurrent.futures, fnmatch, json, os, re, shlex, shutil, subprocess, sys, time
from collections import Counter
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
BASELINE = REPO / 'tools' / 'linux_baseline.json'
WIN = os.name == 'nt'
HIDDEN = 0x08000000 if WIN else 0                       # CREATE_NO_WINDOW
NEEDED = ('cmake', 'ninja', 'gcc', 'g++', 'python3')
DEFAULT_LIFTED_TUS = 'recomp_0010.c,recomp_dispatch.c'
SRC_EXT = {'.c', '.cpp', '.h', '.hpp', '.inc', '.inl', '.in', '.hlsl'}
WIN_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"][ \t]*(windows\.h|d3d11[\w.]*\.h|dxgi[\w.]*\.h|'
                         r'xaudio2[\w.]*\.h|dsound\.h)[ \t]*[>"]', re.I | re.M)
PATCH_INCLUDE = re.compile(r'#[ \t]*include[ \t]*(?:<|\\?")[ \t]*(windows\.h|d3d11[\w.]*\.h|dxgi[\w.]*\.h|'
                           r'xaudio2[\w.]*\.h|dsound\.h)', re.I)          # inside the JSON patch files too
DIAG = re.compile(r'^(?P<file>[^:\n]+):(?P<line>\d+):(?:\d+:)? (?P<fatal>fatal )?error: (?P<msg>.*)$', re.M)
MISSING = re.compile(r'^(?P<hdr>[^:]+): No such file or directory$')
GENERATED = re.compile(r'(^|/)recomp/gen/|^recomp_(types|funcs|bringup)\.h$')


# --- the include ratchet (pure Python, runs anywhere) --------------------------------------------------------------
def scan_includes(repo):
    """Repository-relative paths (posix) of files under kit/source that include a Windows header directly, and
    of patch files under kit/patches that add such an include to the generated code."""
    hits = []
    for top, rx in (('kit/source', WIN_INCLUDE), ('kit/patches', PATCH_INCLUDE)):
        for dirpath, dirnames, filenames in os.walk(repo / top):
            dirnames[:] = sorted(d for d in dirnames if not d.startswith('ffmpeg-') and d != 'gen')  # fetched/generated
            for name in filenames:
                p = Path(dirpath) / name
                try:
                    text = p.read_text(encoding='utf-8', errors='replace')
                except OSError:
                    continue
                if rx.search(text):
                    hits.append(p.relative_to(repo).as_posix())
    return sorted(hits)


def outside_allowed(files, allowed):
    return [f for f in files if not any(fnmatch.fnmatchcase(f, g) for g in allowed)]


# --- the Linux side -------------------------------------------------------------------------------------------------
def missing_tools():
    return [t for t in NEEDED if not shutil.which(t)]


def copy_sources(repo, src):
    """kit/source (source files only) and tools/linux into src/, laid out as in the repository. Files whose size
    and time match are not copied again (reading /mnt/<drive> from WSL is slow); stale files are removed.
    The generated code folder is left alone: copy_lifted manages it."""
    want = set()
    for top in ('kit/source', 'tools/linux'):
        base = repo / top
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if not d.startswith('ffmpeg-') and d != 'gen']
            for name in filenames:
                p = Path(dirpath) / name
                if p.suffix.lower() in SRC_EXT or name == 'CMakeLists.txt' or name.startswith('COPYING'):
                    rel = p.relative_to(repo)
                    want.add(rel.as_posix())
                    dst, st = src / rel, p.stat()
                    try:
                        dt = dst.stat()
                        if dt.st_size == st.st_size and int(dt.st_mtime) == int(st.st_mtime):
                            continue
                    except OSError:
                        pass
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(p, dst)
    gen = 'kit/source/game/src/recomp/gen/'
    for dirpath, dirnames, filenames in os.walk(src):
        for name in filenames:
            rel = (Path(dirpath) / name).relative_to(src).as_posix()
            if rel not in want and not rel.startswith(gen):
                (Path(dirpath) / name).unlink()
    return len(want)


def copy_lifted(lifted, src, tus):
    """The generated headers and the chosen generated units into the work copy (replacing what was there)."""
    gen = src / 'kit' / 'source' / 'game' / 'src' / 'recomp' / 'gen'
    if gen.exists():
        shutil.rmtree(gen)
    if lifted is None:
        return 0
    gen.mkdir(parents=True)
    names = [p.name for p in lifted.glob('*.h')] + list(tus)
    for name in names:
        if not (lifted / name).is_file():
            raise SystemExit('linux_check: %s is not in the generated code folder' % name)
        shutil.copy2(lifted / name, gen / name)
    return len(names)


def run(argv, cwd=None, timeout=None):
    env = dict(os.environ, LC_ALL='C', LANG='C')
    return subprocess.run(argv, cwd=cwd, capture_output=True, text=True, errors='replace', env=env,
                          stdin=subprocess.DEVNULL, timeout=timeout)


def compile_unit(entry):
    t0 = time.time()
    try:
        r = run(shlex.split(entry['command']), cwd=entry['directory'], timeout=1800)
        rc, text = r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        rc, text = -1, 'timed out after 1800 s'
    return entry['file'], rc, text, time.time() - t0


def cause_of(msg):
    """A short cause key for an error message: quoted names become X, except missing headers."""
    m = MISSING.match(msg)
    if m:
        return 'missing header %s' % m.group('hdr')
    return re.sub(r"'[^']*'", "'X'", msg)


def name_of(msg):
    m = re.search(r"'([^']*)'", msg)
    return m.group(1) if m else ''


def check_inside(a, repo):
    t0 = time.time()
    work = Path(os.path.expanduser(a.work or os.environ.get('MA2_LINUX_WORK') or '~/ma2-linux/check'))
    src, build = work / 'src', work / 'build'
    lifted = Path(a.lifted) if a.lifted else None
    tus = [t for t in (a.lifted_tus or DEFAULT_LIFTED_TUS).split(',') if t] if lifted else []
    if tus == ['all']:
        tus = sorted(p.name for p in lifted.glob('*.c'))
    work.mkdir(parents=True, exist_ok=True)
    nfiles = copy_sources(repo, src)
    if lifted and not lifted.is_dir():
        raise SystemExit('linux_check: --lifted %s is not a folder' % lifted)
    copy_lifted(lifted, src, tus)
    if build.exists():
        shutil.rmtree(build)
    cfg = run(['cmake', '-G', 'Ninja', '-S', str(src / 'tools' / 'linux'), '-B', str(build),
               '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON', '-DMA2_LIFTED_TUS=' + ';'.join(tus)], timeout=600)
    if cfg.returncode:
        print(cfg.stdout + cfg.stderr)
        raise SystemExit('linux_check: cmake configure failed')
    entries = json.loads((build / 'compile_commands.json').read_text(encoding='utf-8'))
    t1 = time.time()
    jobs = a.jobs or os.cpu_count() or 4
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(compile_unit, entries))
    t2 = time.time()

    units, causes, names, sites = [], Counter(), Counter(), set()
    srcroot = str(src) + '/'
    for path, rc, text, secs in sorted(results):
        rel = path[len(srcroot):] if path.startswith(srcroot) else path
        errs = [m for m in DIAG.finditer(text)]
        status = 'ok' if rc == 0 else 'failed'
        if rc and not lifted and any(m.group('fatal') and MISSING.match(m.group('msg'))
                                     and GENERATED.search(MISSING.match(m.group('msg')).group('hdr')) for m in errs):
            status = 'skipped'                                       # needs the generated code
        if rc and not errs and status == 'failed':
            errs = []                                                # a crash or timeout: one failure, no errors
        u = {'unit': rel, 'status': status, 'errors': len(errs) if status == 'failed' else 0, 'seconds': round(secs, 1)}
        if status == 'failed':
            u['first'] = ['%s:%s: %s' % (m.group('file')[len(srcroot):] if m.group('file').startswith(srcroot)
                                         else m.group('file'), m.group('line'), m.group('msg'))[:240] for m in errs[:4]]
            if not errs:
                u['note'] = text.strip().splitlines()[-1][:200] if text.strip() else 'exit %d' % rc
            for m in errs:
                c = cause_of(m.group('msg'))
                causes[c] += 1
                n = name_of(m.group('msg'))
                if n and not c.startswith('missing header'):
                    names[n] += 1
                f = m.group('file')
                sites.add((f[len(srcroot):] if f.startswith(srcroot) else f, m.group('line'), m.group('msg')))
        units.append(u)
    failed = [u for u in units if u['status'] == 'failed']
    res = {'mode': 'lifted' if lifted else 'default', 'lifted_tus': tus, 'compiler': run(['gcc', '-dumpfullversion']).stdout.strip(),
           'tus': len(units), 'ok': sum(u['status'] == 'ok' for u in units), 'failed': len(failed),
           'skipped': sum(u['status'] == 'skipped' for u in units), 'errors': sum(u['errors'] for u in failed),
           'error_sites': len(sites), 'top_causes': causes.most_common(15), 'top_names': names.most_common(25),
           'units': units, 'copied_files': nfiles, 'seconds': {'copy_configure': round(t1 - t0, 1),
                                                               'compile': round(t2 - t1, 1), 'jobs': jobs}}
    return res


# --- Windows: run the Linux side in WSL -----------------------------------------------------------------------------
def wsl_path(p):
    p = Path(p).resolve()
    drive = p.drive.rstrip(':').lower()
    if not drive or len(drive) != 1:
        raise SystemExit('linux_check: %s is not on a drive letter WSL can reach' % p)
    return '/mnt/%s/%s' % (drive, p.as_posix()[3:])


def wsl(distro, args, timeout):
    exe = shutil.which('wsl.exe') or shutil.which('wsl')
    if not exe:
        return None
    r = subprocess.run([exe, '-d', distro, '--', *args], capture_output=True, stdin=subprocess.DEVNULL,
                       creationflags=HIDDEN, timeout=timeout)
    dec = lambda b: b.decode('utf-8', errors='replace').replace('\0', '')   # wsl.exe's own messages are UTF-16
    return r.returncode, dec(r.stdout), dec(r.stderr)


def probe(a):
    if not WIN:
        miss = missing_tools()
        return (False, 'missing on this Linux host: ' + ', '.join(miss)) if miss else (True, 'native Linux')
    try:
        r = wsl(a.distro, ['sh', '-c', 'for t in %s; do command -v $t >/dev/null || echo "missing $t"; done'
                           % ' '.join(NEEDED)], 120)
    except subprocess.TimeoutExpired:
        return False, 'WSL did not answer within 120 s'
    if r is None:
        return False, 'WSL is not installed (no wsl.exe)'
    rc, out, err = r
    if rc:
        return False, 'WSL distribution %r is not available: %s' % (a.distro, ((err or out).strip().splitlines() or ['exit %d' % rc])[-1].strip())
    if out.strip():
        return False, 'WSL %s: %s' % (a.distro, ', '.join(out.split('\n')).strip(', '))
    return True, 'WSL %s' % a.distro


def relay_to_wsl(a):
    args = ['python3', wsl_path(Path(__file__)), '--inside', '--distro', a.distro]
    if a.lifted:
        args += ['--lifted', wsl_path(a.lifted)]
    if a.lifted_tus:
        args += ['--lifted-tus', a.lifted_tus]
    if a.work:
        args += ['--work', a.work]
    if a.json:
        args += ['--json', wsl_path(a.json)]
    if a.jobs:
        args += ['--jobs', str(a.jobs)]
    if a.update_baseline:
        args.append('--update-baseline')
    exe = shutil.which('wsl.exe') or shutil.which('wsl')
    p = subprocess.Popen([exe, '-d', a.distro, '--', *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, creationflags=HIDDEN)
    for line in p.stdout:
        sys.stdout.write(line.decode('utf-8', errors='replace').replace('\0', ''))
        sys.stdout.flush()
    return p.wait()


# --- compare and report ---------------------------------------------------------------------------------------------
def compare(res, inc, base):
    """(ok, lines) for the compile numbers and the include count against the baseline."""
    lines, ok = [], True
    want = (base.get('compile') or {}).get(res['mode'])
    if not want:
        lines.append('no %r compile baseline yet: run with --update-baseline' % res['mode'])
    else:
        for key in ('failed', 'errors'):
            if res[key] > want[key]:
                ok = False
                lines.append('FAIL: %s rose from %d to %d' % (key, want[key], res[key]))
            elif res[key] < want[key]:
                lines.append('note: %s fell from %d to %d; update the baseline (--update-baseline)'
                             % (key, want[key], res[key]))
        if res['tus'] != want.get('tus'):
            lines.append('note: %d units, the baseline had %s' % (res['tus'], want.get('tus')))
    wi = base.get('windows_includes') or {}
    known = set(wi.get('outside_allowed') or [])
    if len(inc) > len(known):
        ok = False
        lines.append('FAIL: %d files include Windows headers outside the allowed places, the baseline allows %d'
                     % (len(inc), len(known)))
    elif len(inc) < len(known):
        lines.append('note: Windows-header files outside the allowed places fell from %d to %d; update the baseline'
                     % (len(known), len(inc)))
    for f in sorted(set(inc) - known):
        lines.append('  new: %s (move the Windows code into the platform layer or the renderer backend)' % f)
    return ok, lines


def update_baseline(res, inc, base):
    base.setdefault('compile', {})
    if res is not None:
        base['compile'][res['mode']] = {k: res[k] for k in ('tus', 'ok', 'failed', 'skipped', 'errors', 'compiler')}
        if res['lifted_tus']:
            base['compile'][res['mode']]['lifted_tus'] = res['lifted_tus']
    base.setdefault('windows_includes', {})['outside_allowed'] = inc
    BASELINE.write_text(json.dumps(base, indent=1) + '\n', encoding='utf-8', newline='\n')


def report(res, inc_all, inc):
    print('Linux compile check (%s, gcc %s): %d units: %d ok, %d failed, %d skipped (need generated code); '
          '%d errors at %d places' % (res['mode'], res['compiler'], res['tus'], res['ok'], res['failed'],
                                      res['skipped'], res['errors'], res['error_sites']))
    print('time: copy+configure %.1f s, compile %.1f s on %d jobs' % (
        res['seconds']['copy_configure'], res['seconds']['compile'], res['seconds']['jobs']))
    print('top error causes:')
    for c, n in res['top_causes'][:10]:
        print('  %6d  %s' % (n, c[:150]))
    print('names in the most errors: ' + ', '.join('%s %d' % (k, v) for k, v in res['top_names'][:15]))
    print('failing units (errors):')
    for u in res['units']:
        if u['status'] == 'failed':
            print('  %5d  %s%s' % (u['errors'], u['unit'], ('  ' + u['note']) if u.get('note') else ''))
    print('Windows-header includes: %d files under kit/source, %d outside the allowed places' % (len(inc_all), len(inc)))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--lifted', default=os.environ.get('MA2_LIFTED_DIR') or None)
    ap.add_argument('--lifted-tus')
    ap.add_argument('--work', help='work folder on the Linux side (default ~/ma2-linux/check)')
    ap.add_argument('--distro', default=os.environ.get('MA2_WSL_DISTRO') or 'Ubuntu')
    ap.add_argument('--json', help='write the full result here')
    ap.add_argument('--jobs', type=int)
    ap.add_argument('--update-baseline', action='store_true')
    ap.add_argument('--probe', action='store_true')
    ap.add_argument('--inside', action='store_true', help=argparse.SUPPRESS)
    a = ap.parse_args(argv)
    if a.lifted and not a.lifted.strip():
        a.lifted = None
    if a.probe:
        ok, why = probe(a)
        print(('ok: ' if ok else 'not available: ') + why)
        return 0 if ok else 3
    if WIN:
        ok, why = probe(a)
        if not ok:
            print('linux_check: not available: ' + why)
            return 3
        return relay_to_wsl(a)
    miss = missing_tools()
    if miss:
        print('linux_check: not available: missing ' + ', '.join(miss))
        return 3
    base = json.loads(BASELINE.read_text(encoding='utf-8')) if BASELINE.is_file() else {}
    res = check_inside(a, REPO)
    inc_all = scan_includes(REPO)
    inc = outside_allowed(inc_all, (base.get('windows_includes') or {}).get('allowed') or [])
    report(res, inc_all, inc)
    res['windows_includes'] = {'all': inc_all, 'outside_allowed': inc}
    if a.json:
        Path(a.json).write_text(json.dumps(res, indent=1), encoding='utf-8')
    if a.update_baseline:
        update_baseline(res, inc, base)
        print('baseline written: tools/linux_baseline.json')
        return 0
    ok, lines = compare(res, inc, base)
    for l in lines:
        print(l)
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
