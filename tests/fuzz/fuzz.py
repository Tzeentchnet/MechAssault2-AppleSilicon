"""Fuzz harnesses for every loader that reads files from outside the game (scenario files, settings, caches, update and
relay JSON, installer manifests, recordings). Each harness is tests/fuzz/harness/<name>.json plus its source.

    py -3.13 tests/fuzz/fuzz.py list
    py -3.13 tests/fuzz/fuzz.py regress [--out DIR]           replay every regression input under ASan (the gate runs this)
    py -3.13 tests/fuzz/fuzz.py run NAME --minutes M --out DIR [--seeds DIR ...] [--jobs N]
    py -3.13 tests/fuzz/fuzz.py build NAME --mode fuzz|replay --out DIR
    py -3.13 tests/fuzz/fuzz.py minimize NAME CRASH --out DIR

C/C++ harnesses build with MSVC: /fsanitize=address, plus /fsanitize=fuzzer (libFuzzer) for 'run'. A replay build has
its own main() and runs each input once, so a crash, an ASan report or a hang (past the spec's timeout) fails it.
Python harnesses (spec "python") run a seeded mutation loop in-process; a regression input fails when the loader
raises anything other than the errors it documents.

Spec keys: kind (c|cpp|python), src, slices [[file, [names]]], sources, include, libs, cflags, max_len, timeout,
seed_globs (searched under each --seeds dir), dict.
Regression inputs: tests/fuzz/regress/<name>/* (small, made by hand or minimized; never disc data).
"""
import argparse
import hashlib
import json
import os
import random
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
HARNESS = HERE / 'harness'
REGRESS = HERE / 'regress'
NOWIN = 0x08000000
sys.path.insert(0, str(HERE))
import slice as slicer  # noqa: E402


def specs():
    out = {}
    for p in sorted(HARNESS.glob('*.json')):
        s = json.loads(p.read_text(encoding='utf-8'))
        s['name'] = p.stem
        out[p.stem] = s
    return out


_VCENV = None


def vcenv():
    global _VCENV
    if _VCENV is None:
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
            k, _, v = line.partition('=')
            if k: env[k.upper() if k.upper() == 'PATH' else k] = v
        if 'VCToolsInstallDir' not in env:
            raise SystemExit('vcvars64.bat failed')
        _VCENV = env
    return dict(_VCENV)


def asan_dll(env):
    for d in env.get('PATH', '').split(os.pathsep):
        p = Path(d) / 'clang_rt.asan_dynamic-x86_64.dll'
        if d and p.is_file():
            return p
    return None


def build(spec, mode, out):
    """Builds harness `spec` in `mode` (fuzz | replay) into out/<name>-<mode>/; returns the exe path."""
    name = spec['name']
    work = Path(out) / ('%s-%s' % (name, mode))
    work.mkdir(parents=True, exist_ok=True)
    for i, (src, names) in enumerate(spec.get('slices', [])):
        text = slicer.slice_source(REPO / src, names)
        (work / ('slice%d.inc' % i)).write_text(text, encoding='utf-8', newline='\n')
    env = vcenv()
    cpp = spec.get('kind') == 'cpp'
    flags = ['/nologo', '/Zi', '/O1', '/W3', '/EHsc', '/utf-8', '/D_CRT_SECURE_NO_WARNINGS', '/DNOMINMAX',
             '/fsanitize=address', '/DFUZZ_HARNESS=1']
    if cpp: flags.append('/std:c++20')
    flags += ['/fsanitize=fuzzer'] if mode == 'fuzz' else ['/DFUZZ_REPLAY=1']
    flags += spec.get('cflags', [])
    inc = [work, HERE / 'harness'] + [REPO / d for d in spec.get('include', [])]
    srcs = [HARNESS / spec['src']] + [REPO / s for s in spec.get('sources', [])]
    exe = work / (name + '.exe')
    cl = shutil.which('cl', path=env.get('PATH') or env.get('Path'))
    cmd = [cl] + flags + ['/I%s' % d for d in inc] + [str(s) for s in srcs] + \
          ['/Fo%s\\' % work, '/Fd%s\\' % work, '/Fe%s' % exe, '/link', '/INCREMENTAL:NO'] + spec.get('libs', [])
    r = subprocess.run(cmd, cwd=work, env=env, capture_output=True, text=True, errors='replace', creationflags=NOWIN)
    if r.returncode or not exe.is_file():
        sys.stdout.write('BUILD FAIL %s (%s)\n%s\n' % (name, mode, (r.stdout + r.stderr)[-4000:]))
        return None
    dll = asan_dll(env)
    if dll and not (work / dll.name).is_file():
        shutil.copy2(dll, work / dll.name)
    return exe


def py_loader(spec):
    """The Python harness module: tests/fuzz/harness/<src>, with check(data: bytes) -> None."""
    import importlib.util
    path = HARNESS / spec['src']
    sp = importlib.util.spec_from_file_location('fuzz_' + spec['name'], path)
    mod = importlib.util.module_from_spec(sp)
    sp.loader.exec_module(mod)
    return mod


def regress_inputs(name):
    d = REGRESS / name
    return sorted(p for p in d.iterdir() if p.is_file()) if d.is_dir() else []


def regress(out, only=None):
    failed = []
    total = 0
    for name, spec in specs().items():
        if only and name not in only:
            continue
        inputs = regress_inputs(name)
        if spec.get('kind') == 'python':
            mod = py_loader(spec)
            bad = 0
            for p in inputs:
                try:
                    mod.check(p.read_bytes())
                except Exception as e:   # noqa: BLE001 -- any escape is the failure being tested for
                    print('FAIL %s %s: %s: %s' % (name, p.name, type(e).__name__, e)); bad += 1
            total += len(inputs)
            print('%s %s (%d inputs)' % ('FAIL' if bad else 'PASS', name, len(inputs)))
            if bad: failed.append(name)
            continue
        exe = build(spec, 'replay', out)
        if not exe:
            failed.append(name); continue
        bad = 0
        timeout = spec.get('timeout', 20)
        for p in inputs or [None]:
            args = [str(exe)] + ([str(p)] if p else [])
            env = dict(vcenv(), ASAN_OPTIONS='detect_leaks=0:handle_abort=1:max_malloc_fill_size=1048576:malloc_fill_byte=190', FUZZ_TEMP=str(exe.parent))
            try:
                r = subprocess.run(args, cwd=exe.parent, env=env, capture_output=True, text=True, errors='replace',
                                   stdin=subprocess.DEVNULL, creationflags=NOWIN, timeout=timeout)
                if r.returncode:
                    print('FAIL %s %s: exit %d\n%s' % (name, p.name if p else '(none)', r.returncode, (r.stdout + r.stderr)[-1500:]))
                    bad += 1
            except subprocess.TimeoutExpired:
                print('FAIL %s %s: hang (over %d s)' % (name, p.name if p else '(none)', timeout)); bad += 1
        total += len(inputs)
        print('%s %s (%d inputs)' % ('FAIL' if bad else 'PASS', name, len(inputs)))
        if bad: failed.append(name)
    print('%d harnesses, %d regression inputs, %d failed' % (len(specs()) if not only else len(only), total, len(failed)))
    return 1 if failed else 0


def gather_seeds(spec, seed_dirs, corpus, cap=400, max_bytes=None):
    import glob
    corpus.mkdir(parents=True, exist_ok=True)
    n = 0
    for p in regress_inputs(spec['name']):
        if p.name.startswith('gen_'):   # made in the harness at run time (large and slow by design)
            continue
        shutil.copy2(p, corpus / ('r_' + p.name)); n += 1
    for sd in seed_dirs:
        for g in spec.get('seed_globs', []):
            for f in glob.glob(str(Path(sd) / g), recursive=True):
                f = Path(f)
                if not f.is_file() or n >= cap: continue
                if max_bytes and f.stat().st_size > max_bytes: continue
                h = hashlib.sha1(f.read_bytes()).hexdigest()[:16]
                dst = corpus / ('s_%s%s' % (h, f.suffix))
                if not dst.exists():
                    shutil.copy2(f, dst); n += 1
    return n


def run_python(spec, minutes, out, seed_dirs):
    """Seeded mutation loop for a Python loader; crashing inputs go to out/<name>/crashes."""
    mod = py_loader(spec)
    work = Path(out) / spec['name']
    corpus = work / 'corpus'
    crashes = work / 'crashes'
    crashes.mkdir(parents=True, exist_ok=True)
    gather_seeds(spec, seed_dirs, corpus, max_bytes=spec.get('max_seed_bytes', 4 << 20))
    pool = [p.read_bytes() for p in corpus.iterdir()] or [b'']
    pool += [bytes(x) for x in getattr(mod, 'SEEDS', [])]
    rng = random.Random(1)
    end = time.time() + minutes * 60
    execs = found = 0
    seen = set()
    dict_words = [w.encode() if isinstance(w, str) else w for w in getattr(mod, 'DICT', [])]
    while time.time() < end:
        data = bytearray(rng.choice(pool))
        for _ in range(rng.randint(1, 8)):
            op = rng.randrange(9)
            if op == 0 and data: data[rng.randrange(len(data))] = rng.randrange(256)
            elif op == 1 and data: del data[rng.randrange(len(data)):][:rng.randint(1, 64)]
            elif op == 2: data[rng.randint(0, len(data)):rng.randint(0, len(data))] = bytes(rng.randrange(256) for _ in range(rng.randint(1, 16)))
            elif op == 3 and data:
                i = rng.randrange(len(data)); j = rng.randrange(len(data)); data[i:i] = data[j:j + rng.randint(1, 256)]
            elif op == 4 and dict_words: data[rng.randint(0, len(data)):rng.randint(0, len(data))] = rng.choice(dict_words)
            elif op == 5 and data:
                i = rng.randrange(len(data)); data[i] = rng.choice(b'0123456789-.,:[]{}"\\ \n\x00\xff')
            elif op == 6 and len(data) > 4:
                i = rng.randrange(len(data) - 3); data[i:i + 4] = rng.choice([b'\xff\xff\xff\xff', b'\x00\x00\x00\x80', b'\x00\x00\x00\x00', b'\x7f\xff\xff\xff'])
            elif op == 7: data = data[:rng.randint(0, len(data))]
            elif op == 8 and len(pool) > 1:
                other = rng.choice(pool); data = data[:rng.randint(0, len(data))] + other[rng.randint(0, len(other)):]
        data = bytes(data)
        execs += 1
        try:
            mod.check(data)
            if rng.random() < 0.002 and len(pool) < 2000: pool.append(data)
        except Exception as e:   # noqa: BLE001
            tb = e.__traceback__
            while tb and tb.tb_next: tb = tb.tb_next
            sig = '%s@%s:%s' % (type(e).__name__, Path(tb.tb_frame.f_code.co_filename).name, tb.tb_lineno) if tb else type(e).__name__
            if sig not in seen:
                seen.add(sig); found += 1
                (crashes / ('crash-%s' % hashlib.sha1(data).hexdigest()[:16])).write_bytes(data)
                print('NEW %s: %s %s' % (sig, type(e).__name__, str(e)[:200]), flush=True)
    print('done %s: %d execs in %.0f min, %d distinct failures' % (spec['name'], execs, minutes, found), flush=True)
    return 0


def run(spec, minutes, out, seed_dirs, jobs):
    if spec.get('kind') == 'python':
        return run_python(spec, minutes, out, seed_dirs)
    exe = build(spec, 'fuzz', out)
    if not exe:
        return 1
    work = exe.parent
    corpus = work / 'corpus'
    n = gather_seeds(spec, seed_dirs, corpus, max_bytes=spec.get('max_seed_bytes', 8 << 20))
    (work / 'crashes').mkdir(exist_ok=True)
    print('%s: %d seeds' % (spec['name'], n), flush=True)
    args = [str(exe), str(corpus), '-max_total_time=%d' % int(minutes * 60), '-timeout=%d' % spec.get('timeout', 20),
            '-rss_limit_mb=%d' % spec.get('rss_mb', 4096), '-artifact_prefix=%s\\' % (work / 'crashes'),
            '-max_len=%d' % spec.get('max_len', 1 << 20), '-print_final_stats=1', '-close_fd_mask=3']
    if spec.get('dict'):
        args.append('-dict=%s' % (HARNESS / spec['dict']))
    if jobs > 1:
        args += ['-fork=%d' % jobs, '-ignore_crashes=1', '-ignore_timeouts=1', '-ignore_ooms=1']
    env = dict(vcenv(), ASAN_OPTIONS='detect_leaks=0:handle_abort=1:max_malloc_fill_size=1048576:malloc_fill_byte=190:allocator_may_return_null=1', FUZZ_TEMP=str(work))
    with open(work / 'fuzz.log', 'w', encoding='utf-8', errors='replace') as log:
        r = subprocess.run(args, cwd=work, env=env, stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                           creationflags=NOWIN)
    crashes = sorted((work / 'crashes').glob('*'))
    print('%s: exit %d, %d artifacts in %s' % (spec['name'], r.returncode, len(crashes), work / 'crashes'), flush=True)
    return 0


def minimize(spec, crash, out):
    exe = build(spec, 'fuzz', out)
    if not exe:
        return 1
    dst = exe.parent / ('min-' + Path(crash).name)
    env = dict(vcenv(), ASAN_OPTIONS='detect_leaks=0:handle_abort=1:max_malloc_fill_size=1048576:malloc_fill_byte=190', FUZZ_TEMP=str(exe.parent))
    subprocess.run([str(exe), '-minimize_crash=1', '-runs=20000', '-timeout=%d' % spec.get('timeout', 20),
                    '-exact_artifact_path=%s' % dst, str(crash)], cwd=exe.parent, env=env,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=NOWIN)
    print(dst if dst.is_file() else 'no smaller input')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('cmd', choices=['list', 'regress', 'run', 'build', 'minimize'])
    ap.add_argument('name', nargs='?')
    ap.add_argument('crash', nargs='?')
    ap.add_argument('--out', default=os.path.join(os.environ.get('TEMP', '.'), 'ma2-fuzz'))
    ap.add_argument('--mode', default='replay')
    ap.add_argument('--minutes', type=float, default=1)
    ap.add_argument('--seeds', action='append', default=[])
    ap.add_argument('--jobs', type=int, default=1)
    ap.add_argument('--only', action='append')
    a = ap.parse_args()
    sp = specs()
    if a.cmd == 'list':
        for n, s in sp.items():
            print('%-16s %-6s %3d regression inputs  %s' % (n, s.get('kind', 'c'), len(regress_inputs(n)), s.get('about', '')))
        return 0
    if a.cmd == 'regress':
        return regress(a.out, a.only or ([a.name] if a.name else None))
    if a.name not in sp:
        raise SystemExit('unknown harness %r (fuzz.py list)' % a.name)
    if a.cmd == 'build':
        return 0 if build(sp[a.name], a.mode, a.out) else 1
    if a.cmd == 'run':
        return run(sp[a.name], a.minutes, a.out, a.seeds, a.jobs)
    if a.cmd == 'minimize':
        return minimize(sp[a.name], a.crash, a.out)


if __name__ == '__main__':
    sys.exit(main())
