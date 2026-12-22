"""Run the installer test suites one process per file, as the 1.x release tooling does (tools/release.py run_suites).

    py -3.13 tools/run_suites.py [tests/installer] [--pattern test_*.py] [--jobs N] [--suite-timeout S]

One process per suite matters: some suites patch installer modules for the whole process (tests/installer/rig.py replaces
precheck.default_install_folder), which breaks other suites when every file runs in one `unittest discover`.

Suites run --jobs at a time (default %MA2_SUITE_JOBS%, else 4; 1 = one after another), the slowest first, so the total
is close to the slowest suite instead of the sum. Each suite is its own process with its own temporary folders, and the
suites already ran side by side across worktrees. Prints one line per suite as it ends; a suite that fails also prints
its last 40 lines. A suite counts as failed when it exits non-zero, when its output says FAILED or ERROR, or when it
ran past --suite-timeout (default 900 s; its process tree is ended). The last line is always
"N suites, M failed[: names]" and the exit code is 1 exactly when M > 0 (tools/gate.py reads both).
"""
import argparse, os, re, subprocess, sys, threading, time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SKIP = {'test_fake.py'}          # a helper the stub tests start, not a suite (as in tools/release.py)
WIN = os.name == 'nt'
HIDDEN = 0x08000000 if WIN else 0
# Started first (longest first) so they overlap with the many short suites (timings of 2026-12-04, gate quick).
SLOW = ['test_v115', 'test_v117', 'test_snd_122', 'test_v114', 'test_v116', 'test_wine_121', 'test_reliability',
        'test_v117_selfupdate', 'test_stub_lzma', 'test_shader_seed_harvest', 'test_engine']


def summary(text):
    ran = re.findall(r'^Ran (\d+) tests?', text, re.M)
    fails = re.findall(r'^(?:FAIL|ERROR): (\w+)', text, re.M)
    if ran:
        ok = re.search(r'^OK\b', text, re.M) and not re.search(r'^FAILED\b', text, re.M)
        return 'ran %s, %s' % (ran[-1], 'OK' if ok else 'FAILED %s' % ','.join(fails))
    return (text.strip().splitlines() or ['no output'])[-1][:200]


def failed(rc, text):
    """The suite's verdict: its exit code, and its own report (a suite whose runner swallows the exit code still fails)."""
    return rc != 0 or bool(re.search(r'^FAILED\b', text, re.M)) or 'FAILED' in summary(text)


def order(suites):
    rank = {n: i for i, n in enumerate(SLOW)}
    return sorted(suites, key=lambda t: (rank.get(t.stem, len(SLOW)), t.name))


def run_one(t, env, timeout):
    t0 = time.time()
    p = subprocess.Popen([sys.executable, '-B', str(t)], cwd=str(REPO), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, env=env, creationflags=HIDDEN)
    buf = []
    reader = threading.Thread(target=lambda: buf.append(p.stdout.read()), daemon=True)
    reader.start()
    try:
        rc = p.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        if WIN:
            subprocess.run(['taskkill', '/T', '/F', '/PID', str(p.pid)], capture_output=True, creationflags=HIDDEN)
        else:
            p.kill()
        p.wait()
        rc = -1
    reader.join(30)
    p.stdout.close()
    text = (buf[0] if buf else b'').decode('utf-8', errors='replace').replace('\r\n', '\n')
    if rc == -1:
        text += '\n[run_suites] %s timed out after %d s\n' % (t.stem, timeout)
    return t, rc, text, time.time() - t0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('folder', nargs='?', default=str(REPO / 'tests' / 'installer'))
    ap.add_argument('--pattern', default='test_*.py')
    ap.add_argument('--jobs', type=int, default=int(os.environ.get('MA2_SUITE_JOBS') or 4))
    ap.add_argument('--suite-timeout', type=int, default=900)
    a = ap.parse_args(argv)
    suites = order([t for t in Path(a.folder).glob(a.pattern) if t.name not in SKIP])
    bad = []
    env = dict(os.environ, PYTHONIOENCODING='utf-8', PYTHONUNBUFFERED='1')
    with ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        futs = [pool.submit(run_one, t, env, a.suite_timeout) for t in suites]
        for f in as_completed(futs):
            t, rc, text, secs = f.result()
            print('%s: exit %d, %s (%.0f s)' % (t.stem, rc, summary(text), secs), flush=True)
            if failed(rc, text):
                bad.append(t.stem)
                print('\n'.join('    ' + l for l in text.strip().splitlines()[-40:]), flush=True)
    bad.sort()
    print('%d suites, %d failed%s' % (len(suites), len(bad), (': ' + ', '.join(bad)) if bad else ''))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
