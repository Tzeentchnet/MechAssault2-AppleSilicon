"""One command for the gates: checks that must pass before a commit, a merge or a release.

    py -3.13 tools/gate.py <quick|task|linux|rc> [--base REF] [--private DIR] [--out DIR] [--force]

Profiles (docs/gates.md has the details):
  quick   privacy scan, commit identity and trailers on base..HEAD, versions, Python unit tests, game C tests,
          switch registry, leak scan (needs --private), the /utf-8 source guard, git diff --check. Target: under
          10 minutes.
  task    quick + a release build (editor rebuilt only when editor/ changed) + a comparison of the packed files
          against the installer built from the merge base of --base (built once per commit, then cached).
  linux   parked: the Linux compile check alone (skipped without WSL); not part of quick.
  rc      not implemented here yet: prints what it will run and exits with code 2.
  features 2.0 feature lanes (tools/features.py): their switches are off by default (also in quick), and with
          them off the merged build plays like the shipped release (`gate.py features --help`).
  compare whole-game A/B comparison of two game configurations (tools/compare.py; `gate.py compare --help`).

--base   default: main on release/* branches, else v2.
--out    default: %MA2_GATE_OUT%, else %SystemDrive%\\MA2Gate. Holds the cache, the logs and the result files.
         Each run logs and works in its own <out>/runs/<worktree>-<commit>-<pid> folder (logs/, work/), so gate runs
         of several worktrees can share one --out: their test exes, builds and logs never collide. The run's work/
         is deleted when it ends; run folders older than 3 days are pruned. The cache file is merged under a lock,
         and the base-installer build is built once under a lock.
--force  rerun every gate, ignoring the cache.
--low    run the gate commands at below-normal priority (unattended runs; on a busy PC this can stretch a
         gate many times over).

Each gate declares its inputs as path globs. A gate whose inputs (and this file) are unchanged since its last pass
is not run again; it is reported as "cached". The tool writes <out>/gate-<profile>-<commit>.json and a short .md
beside it. Exit code 0 only when every gate that ran (or was cached) passed; 1 otherwise; 2 for rc.
Every child process runs without a window.
"""
import argparse, contextlib, hashlib, importlib.util, io, json, os, re, shutil, subprocess, sys, time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
WIN = os.name == 'nt'
HIDDEN = 0x08000000 if WIN else 0                         # CREATE_NO_WINDOW
BELOW_NORMAL = 0x00004000 if WIN else 0                   # BELOW_NORMAL_PRIORITY_CLASS, with --low
CHILD_FLAGS = HIDDEN                                      # the flags of gate children (run_logged)
IDENT = 'Mazillion <356046491+Mazillion@users.noreply.github.com>'
TRAILER = re.compile(r'^\s*(Co-Authored-By:|Generated with)', re.I | re.M)
INSTALLER = 'installer.exe'                                # the base installer's name in the gate's cache


def dist_installer(tree):
    """The installer build_release.py writes to <tree>/dist: kit/installer/selfupdate.py ASSET (1.2.0 renamed it to
    'MechAssault 2 Expanded Installer.exe'); trees without that file used the old name."""
    m = re.search(r"^ASSET\s*=\s*'([^']+)'", (Path(tree) / 'kit' / 'installer' / 'selfupdate.py').read_text(encoding='utf-8'),
                  re.M) if (Path(tree) / 'kit' / 'installer' / 'selfupdate.py').is_file() else None
    return Path(tree) / 'dist' / (m.group(1) if m else 'MechAssault 2 Recomp Installer.exe')
EDITOR_EXE = 'MA2 Scenario Editor.exe'
TAIL_LINES = 30

# ---------------------------------------------------------------------------------------------------------------
# The gate table. One entry per gate:
#   name      short id (also the cache key and the log file name)
#   profiles  profiles that run it ('quick' gates also run in 'task')
#   cmd       argv run in the repository root; {py} {out} {private} {base} are filled in.  Or
#   fn        the name of a function below, fn(ctx) -> (ok, text[, summary])
#   inputs    path globs (repository-relative, '**' = any depth, '!glob' excludes). Their content is hashed.
#   requires  repository files that must exist, else the gate is skipped as "not present"
#   probe     argv run before the gate (not when cached); a non-zero exit skips the gate with its last output line
#   timeout   seconds (default 1800)
#   verdict   'suites': the step passes only when its exit code is 0 AND its output ends with "N suites, 0 failed"
#   cmd placeholders: {work} = this run's own work folder (never shared with another gate run)
# ---------------------------------------------------------------------------------------------------------------
GATES = [
    {'name': 'privacy', 'profiles': ['quick'], 'cmd': ['{py}', 'tools/privacy_scan.py'], 'inputs': ['**']},
    {'name': 'identity', 'profiles': ['quick'], 'fn': 'gate_identity', 'inputs': []},
    {'name': 'versions', 'profiles': ['quick'], 'fn': 'gate_versions',
     'inputs': ['VERSION', 'kit/installer/data/release.json', 'kit/source/game/src/ma2_release.h',
                'editor/src/app/version.h', 'editor/res/editor.rc', 'tools/build_release.py', 'tools/deps.lock.json']},
    {'name': 'py-installer', 'profiles': ['quick'], 'timeout': 3600,
     'cmd': ['{py}', 'tools/run_suites.py', 'tests/installer'],         # one process per suite, as tools/release.py
     'verdict': 'suites',                       # pass only when run_suites' own "N suites, 0 failed" line agrees
     'inputs': ['kit/**', 'installer-exe/**', 'report-helper/**', 'relay/**', 'tools/**', 'tests/installer/**', 'VERSION',
                '!tools/gate.py']},
    {'name': 'py-release', 'profiles': ['quick'],
     'cmd': ['{py}', '-m', 'unittest', 'discover', '-s', 'tests/release', '-p', 'test_*.py'],
     'inputs': ['tools/release.py', 'tools/build_release.py', 'tests/release/**', 'VERSION', 'kit/installer/data/**',
                'kit/source/game/src/ma2_release.h', 'editor/src/app/version.h', 'editor/res/editor.rc',
                'kit/defaults/Docs/**', '.github/**']},
    {'name': 'py-gate', 'profiles': ['quick'],
     'cmd': ['{py}', '-m', 'unittest', 'discover', '-s', 'tests', '-p', 'test_gate.py'],
     'inputs': ['tests/test_gate.py', 'tools/compare.py', 'tools/game_run.py', 'tools/botrec.py', 'tools/features.py',
                'tools/features.json', 'tools/switches.json']},
    {'name': 'game-c', 'profiles': ['quick'], 'cmd': ['{py}', 'tests/game/run_tests.py', '--out', '{work}/game-tests'],
     'inputs': ['tests/game/**', 'kit/source/game/src/**', 'kit/source/runtime/src/**']},
    {'name': 'fuzz-regress', 'profiles': ['quick'],     # 1.2.4: replays every loader's regression inputs under ASan
     'cmd': ['{py}', 'tests/fuzz/fuzz.py', 'regress', '--out', '{out}/work/fuzz-regress'], 'timeout': 3600,
     'requires': ['tests/fuzz/fuzz.py'],
     'inputs': ['tests/fuzz/**', 'kit/source/**', 'kit/installer/**', 'editor/src/**', 'editor/models/**', 'installer-exe/**',
                'report-helper/**']},
    {'name': 'runtime-c', 'profiles': ['quick'],        # 1.2.4: unit tests of the hand-written runtime (tests/runtime)
     'cmd': ['{py}', 'tests/runtime/run_tests.py', '--out', '{out}/work/runtime-tests'],
     'requires': ['tests/runtime/run_tests.py'], 'inputs': ['tests/runtime/**', 'kit/source/runtime/**']},
    {'name': 'switch-registry', 'profiles': ['quick'], 'cmd': ['{py}', 'tools/switch_registry.py', 'check'],
     'requires': ['tools/switch_registry.py'], 'inputs': ['**', '!docs/**']},
    {'name': 'leak-scan', 'profiles': ['quick'], 'cmd': ['{py}', 'tools/leak_scan.py', '--private', '{private}'],
     'requires': ['tools/leak_scan.py'], 'inputs': ['**']},
    {'name': 'features', 'profiles': ['quick'], 'cmd': ['{py}', 'tools/features.py', '--static'],
     'requires': ['tools/features.py', 'tools/features.json'],
     'inputs': ['tools/features.py', 'tools/features.json', 'tools/switches.json']},
    {'name': 'utf8', 'profiles': ['quick'], 'cmd': ['{py}', 'tools/utf8_guard.py'], 'requires': ['tools/utf8_guard.py'],
     'inputs': ['kit/source/**', 'editor/**', 'tools/utf8_guard.py']},
    {'name': 'diff-check', 'profiles': ['quick'], 'fn': 'gate_diff_check', 'inputs': ['**']},
    {'name': 'linux', 'profiles': ['linux'], 'cmd': ['{py}', 'tools/linux_check.py'],
     'probe': ['{py}', 'tools/linux_check.py', '--probe'], 'requires': ['tools/linux_check.py'],
     'inputs': ['kit/source/**', 'tools/linux_check.py', 'tools/linux_baseline.json', 'tools/linux/**']},
    {'name': 'runtime-stress', 'profiles': ['task'],    # 1.2.4: the runtime tests three times over, with the stress harness
     'cmd': ['{py}', 'tests/runtime/run_tests.py', '--out', '{out}/work/runtime-tests', '--stress', '--repeat', '3'],
     'requires': ['tests/runtime/run_tests.py'], 'inputs': ['tests/runtime/**', 'kit/source/runtime/**']},
    {'name': 'build', 'profiles': ['task'], 'fn': 'gate_build', 'timeout': 7200,
     'inputs': ['kit/**', 'editor/**', 'installer-exe/**', 'report-helper/**', 'VERSION', 'tools/build_release.py',
                'tools/fetch_deps.py', 'tools/deps.lock.json', 'tools/privacy_scan.py']},
    {'name': 'kit-diff', 'profiles': ['task'], 'fn': 'gate_kit_diff',
     'inputs': ['kit/**', 'editor/**', 'installer-exe/**', 'report-helper/**', 'VERSION', 'tools/build_release.py',
                'tools/fetch_deps.py', 'tools/deps.lock.json', 'tools/privacy_scan.py', 'tools/kit_diff.py']},
]

RC_PLAN = [
    'fresh install from the single-file installer (hidden, own data folder)',
    'update from the previous release (installer A/B)',
    'fault injection (tests/installer/gate_faults.json), low memory, window flows',
    'full game matrix: every mission to its first frame, every map x mode for 60 s, soak',
    'binary privacy scan of the release files, the kept install',
]


# --- helpers ----------------------------------------------------------------------------------------------------
def git(repo, *args, check=False):
    r = subprocess.run(['git', *args], cwd=str(repo), capture_output=True, text=True, encoding='utf-8',
                       errors='replace', stdin=subprocess.DEVNULL, creationflags=HIDDEN)
    if check and r.returncode:
        raise RuntimeError('git %s: %s' % (' '.join(args), r.stderr.strip()))
    return r


def glob_rx(pattern):
    """'**' = any depth (also none), '*' and '?' stay inside one path segment."""
    out, i = '', 0
    while i < len(pattern):
        if pattern.startswith('**/', i):
            out += '(?:.*/)?'; i += 3
        elif pattern.startswith('**', i):
            out += '.*'; i += 2
        elif pattern[i] == '*':
            out += '[^/]*'; i += 1
        elif pattern[i] == '?':
            out += '[^/]'; i += 1
        else:
            out += re.escape(pattern[i]); i += 1
    return re.compile(out + r'\Z')


def tree_state(repo):
    """{path: content id} of every file git would commit: the index blob ids, with modified and untracked files
    (not ignored) hashed from disk."""
    state = {}
    r = git(repo, 'ls-files', '-s', '-z', check=True)
    for ent in r.stdout.split('\0'):
        if '\t' in ent:
            meta, path = ent.split('\t', 1)
            state[path] = meta.split()[1]
    r = git(repo, 'status', '--porcelain=v1', '-z', '-uall', check=True)
    items = r.stdout.split('\0')
    i = 0
    while i < len(items):
        ent = items[i]; i += 1
        if len(ent) < 4:
            continue
        xy, path = ent[:2], ent[3:]
        if 'R' in xy or 'C' in xy:
            i += 1                                                   # the old name follows
        p = Path(repo) / path
        if p.is_file():
            state[path] = 'w:' + hashlib.sha256(p.read_bytes()).hexdigest()
        else:
            state.pop(path, None)
    return state


def match_inputs(state, globs):
    inc = [glob_rx(g) for g in globs if not g.startswith('!')]
    exc = [glob_rx(g[1:]) for g in globs if g.startswith('!')]
    return sorted((p, h) for p, h in state.items()
                  if any(rx.match(p) for rx in inc) and not any(rx.match(p) for rx in exc))


def inputs_hash(gate, state, code_id, extra=''):
    h = hashlib.sha256()
    h.update(json.dumps([gate['name'], gate.get('cmd') or gate.get('fn'), code_id, extra,
                         '%d.%d.%d' % sys.version_info[:3]]).encode())
    for p, ident in match_inputs(state, gate['inputs']):
        h.update(('%s\0%s\n' % (p, ident)).encode('utf-8'))
    return h.hexdigest()


def tail(text, n=TAIL_LINES):
    return '\n'.join(text.rstrip().splitlines()[-n:])


def run_logged(argv, cwd, log, timeout, env=None):
    """Run hidden with stdout+stderr to log; kill only this process tree on timeout. Returns (rc, text)."""
    log.parent.mkdir(parents=True, exist_ok=True)
    env = dict(env or os.environ, PYTHONIOENCODING='utf-8', PYTHONUNBUFFERED='1')
    with open(log, 'w', encoding='utf-8', errors='replace') as f:
        p = subprocess.Popen(argv, cwd=str(cwd), stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                             env=env, creationflags=CHILD_FLAGS)
        try:
            rc = p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            if WIN:
                subprocess.run(['taskkill', '/T', '/F', '/PID', str(p.pid)], capture_output=True, creationflags=HIDDEN)
            else:
                p.kill()
            p.wait()
            rc = -1
            f.write('\n[gate] timed out after %d s\n' % timeout)
    return rc, Path(log).read_text(encoding='utf-8', errors='replace')


def logs_dir(ctx):
    """This run's log folder (<out>/runs/<run>/logs); <out>/logs for callers that built ctx by hand."""
    return Path(ctx.get('logs') or Path(ctx['out']) / 'logs')


def work_dir(ctx):
    """This run's work folder (<out>/runs/<run>/work), deleted when the run ends."""
    return Path(ctx.get('work') or Path(ctx['out']) / 'work')


def run_id(repo, head_sha, pid=None):
    """<worktree folder>-<commit 10>-<pid>: unique per gate process, readable in the runs/ listing."""
    name = re.sub(r'[^A-Za-z0-9._-]+', '_', Path(repo).resolve().name)[:40] or 'repo'
    return '%s-%s-%d' % (name, head_sha[:10], os.getpid() if pid is None else pid)


def prune_runs(out, keep_s=3 * 86400, now=None):
    """Delete run folders of other gate runs older than keep_s (by folder time); returns their names."""
    now = time.time() if now is None else now
    gone = []
    for d in sorted((Path(out) / 'runs').glob('*')):
        try:
            if d.is_dir() and now - d.stat().st_mtime > keep_s:
                shutil.rmtree(d, ignore_errors=True)
                gone.append(d.name)
        except OSError:
            pass
    return gone


def pid_alive(pid):
    """True while process `pid` runs (Windows: OpenProcess + GetExitCodeProcess; elsewhere os.kill(pid, 0))."""
    if pid == os.getpid():
        return True
    if WIN:
        import ctypes
        k = ctypes.windll.kernel32
        h = k.OpenProcess(0x1000, False, int(pid))                 # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return ctypes.GetLastError() == 5                      # access denied: it exists
        try:
            code = ctypes.c_ulong()
            return bool(k.GetExitCodeProcess(h, ctypes.byref(code))) and code.value == 259   # STILL_ACTIVE
        finally:
            k.CloseHandle(h)
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


@contextlib.contextmanager
def file_lock(path, timeout=7200):
    """An exclusive lock held by creating `path` (O_EXCL); a lock older than timeout (a killed gate) is taken over."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    t0 = time.time()
    while True:
        try:
            fd = os.open(str(path), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, str(os.getpid()).encode()); os.close(fd)
            break
        except (FileExistsError, PermissionError):                  # PermissionError: the file is being deleted (Windows)
            try:
                holder = int(path.read_text().strip() or 0)
            except (OSError, ValueError):
                holder = 0
            try:
                if (holder and not pid_alive(holder)) or time.time() - path.stat().st_mtime > timeout:
                    path.unlink()                                    # its gate was killed, or it is older than timeout
                    continue
            except OSError:
                continue
            if time.time() - t0 > timeout:
                raise TimeoutError('lock %s held for %d s' % (path, timeout))
            time.sleep(0.2)
    try:
        yield
    finally:
        for _ in range(250):                                         # a waiter reading the PID can hold it open a moment
            try:
                path.unlink()
                break
            except FileNotFoundError:
                break
            except OSError:
                time.sleep(0.02)


def save_cache(cache_file, cache, names):
    """Write this run's entries for `names` into the shared cache file: re-read under the lock and merge, so two
    gate runs that end together keep each other's entries; written to a temporary file and renamed."""
    cache_file = Path(cache_file)
    with file_lock(cache_file.with_suffix('.lock'), timeout=120):
        try:
            cur = json.loads(cache_file.read_text(encoding='utf-8'))
        except (OSError, ValueError):
            cur = {}
        for n in names:
            if n in cache:
                cur[n] = cache[n]
            else:
                cur.pop(n, None)
        tmp = cache_file.with_name('%s.%d.tmp' % (cache_file.name, os.getpid()))
        tmp.write_text(json.dumps(cur, indent=1), encoding='utf-8')
        os.replace(str(tmp), str(cache_file))


def suites_verdict(rc, text):
    """py-installer: pass only when run_suites exited 0 and its last summary line says 0 failed."""
    m = re.findall(r'^(\d+) suites, (\d+) failed', text, re.M)
    if not m:
        return False, 'no suite summary (exit %d)' % rc
    n, bad = int(m[-1][0]), int(m[-1][1])
    if rc != 0 or bad:
        return False, '%d of %d suites failed (exit %d)' % (bad, n, rc)
    return True, '%d suites, 0 failed' % n


def default_base(repo):
    branch = git(repo, 'rev-parse', '--abbrev-ref', 'HEAD').stdout.strip()
    return 'main' if branch.startswith('release/') else 'v2'


def default_out():
    env = os.environ.get('MA2_GATE_OUT')
    if env:
        return Path(env)
    if WIN:
        return Path(os.environ.get('SystemDrive', 'C:') + '\\') / 'MA2Gate'
    return REPO / '_work' / 'gate'


# --- identity and trailers on a commit range ------------------------------------------------------------------
def check_range(repo, base, head='HEAD'):
    """Problems with the commits in base..head: author and committer must be IDENT; no co-author or
    generated-with trailer. Returns a list of strings (empty = clean)."""
    r = git(repo, 'log', '--format=%H%x00%an <%ae>%x00%cn <%ce>%x00%B%x01', '%s..%s' % (base, head))
    if r.returncode:
        return ['git log %s..%s failed: %s' % (base, head, r.stderr.strip())]
    probs = []
    for rec in r.stdout.split('\x01'):
        rec = rec.strip('\n')
        if not rec:
            continue
        sha, author, committer, body = (rec.split('\0') + ['', '', ''])[:4]
        if author != IDENT:
            probs.append('%s author is %s' % (sha[:10], author))
        if committer != IDENT:
            probs.append('%s committer is %s' % (sha[:10], committer))
        m = TRAILER.search(body)
        if m:
            probs.append('%s has a trailer: %s' % (sha[:10], body[m.start():].strip().splitlines()[0][:80]))
    return probs


def count_range(repo, base, head='HEAD'):
    r = git(repo, 'rev-list', '--count', '%s..%s' % (base, head))
    return int(r.stdout.strip() or 0) if r.returncode == 0 else 0


# --- gate functions ---------------------------------------------------------------------------------------------
def gate_identity(ctx):
    probs = check_range(ctx['repo'], ctx['base'])
    for var in ('GIT_AUTHOR_IDENT', 'GIT_COMMITTER_IDENT'):         # the next commit here
        v = git(ctx['repo'], 'var', var).stdout.strip()
        if not v.startswith(IDENT + ' '):
            probs.append('configured %s is %s' % (var, v.rsplit(' ', 2)[0]))
    n = count_range(ctx['repo'], ctx['base'])
    text = '%d commit(s) in %s..HEAD checked\n' % (n, ctx['base']) + '\n'.join(probs)
    return not probs, text, '%d commits' % n


def gate_versions(ctx):
    spec = importlib.util.spec_from_file_location('ma2_build_release', ctx['repo'] / 'tools' / 'build_release.py')
    mod = importlib.util.module_from_spec(spec)
    buf, ok = io.StringIO(), True
    with contextlib.redirect_stdout(buf):
        try:
            spec.loader.exec_module(mod)
            mod.versions()
        except SystemExit as e:
            print(e); ok = False
    want = json.loads((ctx['repo'] / 'tools' / 'deps.lock.json').read_text(encoding='utf-8'))['python']['version']
    have = '%d.%d.%d' % sys.version_info[:3]
    if have != want:
        buf.write('Python %s, deps.lock pins %s\n' % (have, want)); ok = False
    else:
        buf.write('Python %s as pinned\n' % have)
    return ok, buf.getvalue()


def crlf_throughout(data):
    """Does every line of `data` end in CRLF (at least one line; a last line without a newline is ignored)?"""
    if data is None or b'\n' not in data: return False
    return all(line.endswith(b'\r') for line in data.split(b'\n')[:-1])


def diff_check(repo, old_ref, new_ref, args):
    """`git diff --check <args>` minus one false finding: git counts the CR of a CRLF line as trailing whitespace. A finding is
    dropped only when the file is CRLF throughout both before (old_ref) and after (new_ref; None = the working tree) and the
    line has nothing else at its end. So a CRLF file stays CRLF (.gitattributes keeps every file byte for byte), while a new
    CRLF file, CRLF lines in an LF file and real trailing spaces still fail. Returns (ok, findings kept, findings dropped)."""
    r = git(repo, 'diff', '--check', *args)
    if not r.returncode: return True, '', 0
    if not r.stdout.strip(): return False, r.stderr.strip(), 0
    blobs = {}
    def blob(ref, path):
        if (ref, path) not in blobs:
            if ref is None:
                try: blobs[ref, path] = (Path(repo) / path).read_bytes()
                except OSError: blobs[ref, path] = None
            else:
                b = subprocess.run(['git', 'show', '%s:%s' % (ref, path)], cwd=str(repo), capture_output=True,
                                   stdin=subprocess.DEVNULL, creationflags=HIDDEN)
                blobs[ref, path] = b.stdout if b.returncode == 0 else None
        return blobs[ref, path]
    kept, dropped, drop = [], 0, False
    for line in r.stdout.splitlines():
        m = re.match(r'^(.+?):(\d+): trailing whitespace\.$', line)
        if m:
            path, n = m.group(1), int(m.group(2))
            new = blob(new_ref, path)
            lines = new.split(b'\n') if new is not None else []
            drop = (crlf_throughout(blob(old_ref, path)) and crlf_throughout(new) and 0 < n < len(lines)
                    and not lines[n - 1][:-1].endswith((b' ', b'\t')))
            dropped += drop
        elif not line.startswith('+'):
            drop = False
        if not drop: kept.append(line)
    return not kept, '\n'.join(kept), dropped


def gate_diff_check(ctx):
    out, ok = [], True
    repo = ctx['repo']
    mb = git(repo, 'merge-base', ctx['base'], 'HEAD').stdout.strip() or ctx['base']
    for args, old_ref, new_ref, what in ((['%s...HEAD' % ctx['base']], mb, 'HEAD', 'commits since %s' % ctx['base']),
                                         (['HEAD'], 'HEAD', None, 'uncommitted changes')):
        good, text, dropped = diff_check(repo, old_ref, new_ref, args)
        if not good:
            ok = False
            out.append('%s:\n%s' % (what, text))
        else:
            out.append('%s: clean%s' % (what, ' (%d CRLF line(s) in CRLF files not counted)' % dropped if dropped else ''))
    return ok, '\n'.join(out)


def changed_since(repo, base_sha, prefix):
    """Files under prefix that differ between base_sha and the working tree (committed or not, untracked too)."""
    r = git(repo, 'diff', '--name-only', base_sha, '--', prefix)
    names = [l for l in r.stdout.splitlines() if l]
    r = git(repo, 'ls-files', '-o', '--exclude-standard', '--', prefix)
    return names + [l for l in r.stdout.splitlines() if l]


def build_release(repo, build_dir, log, timeout, skip_editor):
    argv = [sys.executable, str(repo / 'tools' / 'build_release.py'), '--build-dir', str(build_dir)]
    if skip_editor:
        argv.append('--skip-editor')
    rc, text = run_logged(argv, repo, log, timeout)
    if build_dir.exists():
        shutil.rmtree(build_dir, ignore_errors=True)                # the neutral source copy and objects
    return rc, text


def base_build(ctx, base_sha, timeout):
    """The installer and editor built from base_sha, cached under <out>/cache/base-<sha>. Built once."""
    cache = ctx['out'] / 'cache' / ('base-' + base_sha[:12])
    exe, ed = cache / INSTALLER, cache / EDITOR_EXE
    if exe.is_file() and ed.is_file():
        return exe, ed, 'base %s: cached build' % base_sha[:10]
    with file_lock(ctx['out'] / 'cache' / ('base-' + base_sha[:12] + '.lock'), timeout=timeout):
        if exe.is_file() and ed.is_file():                         # another gate run built it while we waited
            return exe, ed, 'base %s: cached build (built by another gate run)' % base_sha[:10]
        return base_build_locked(ctx, base_sha, timeout, cache, exe, ed)


def base_build_locked(ctx, base_sha, timeout, cache, exe, ed):
    src = work_dir(ctx) / ('base-src-' + base_sha[:12])
    repo = ctx['repo']
    if src.exists():
        git(repo, 'worktree', 'remove', '--force', str(src))
        shutil.rmtree(src, ignore_errors=True)
    git(repo, 'worktree', 'add', '--detach', str(src), base_sha, check=True)
    try:
        for rel in (('kit', 'toolkit', 'vendor', 'capstone'),        # fetched dependencies, git-ignored
                    ('kit', 'defaults', 'SDL3')):                       # SDL3: the shipped line packs it since 1.2.2
            dep = repo.joinpath(*rel)
            if dep.is_dir():
                shutil.copytree(dep, src.joinpath(*rel))
        rc, text = build_release(src, work_dir(ctx) / 'build-base', logs_dir(ctx) / 'build-base.log',
                                 timeout, skip_editor=False)
        if rc:
            raise RuntimeError('base build of %s failed (%d):\n%s' % (base_sha[:10], rc, tail(text)))
        cache.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src / 'kit' / 'editor' / EDITOR_EXE, ed)
        shutil.copy2(dist_installer(src), exe)                  # last: its presence marks a complete cache
    finally:
        git(repo, 'worktree', 'remove', '--force', str(src))
        shutil.rmtree(src, ignore_errors=True)
        git(repo, 'worktree', 'prune')
    return exe, ed, 'base %s: built' % base_sha[:10]


def gate_build(ctx):
    repo, base_sha = ctx['repo'], ctx['base_sha']
    t0 = time.time()
    try:
        base_exe, base_ed, how = base_build(ctx, base_sha, ctx['timeout'])
    except Exception as e:
        return False, str(e), 'base build failed'
    lines = ['%s (%.0f s)' % (how, time.time() - t0)]
    ed_changed = changed_since(repo, base_sha, 'editor')
    skip = not ed_changed
    if skip:                                                         # editor unchanged: pack the base build's editor
        (repo / 'kit' / 'editor').mkdir(parents=True, exist_ok=True)
        shutil.copy2(base_ed, repo / 'kit' / 'editor' / EDITOR_EXE)
        lines.append('editor/ unchanged since %s: --skip-editor (editor from the base build)' % base_sha[:10])
    else:
        lines.append('editor/ changed (%d files): full build' % len(ed_changed))
    t1 = time.time()
    rc, text = build_release(repo, work_dir(ctx) / 'build-head', logs_dir(ctx) / 'build-head.log',
                             ctx['timeout'], skip_editor=skip)
    lines.append('head build %s (%.0f s)' % ('ok' if rc == 0 else 'FAILED rc=%d' % rc, time.time() - t1))
    if rc:
        return False, '\n'.join(lines) + '\n' + tail(text), 'head build failed'
    task = ctx['out'] / 'task'
    task.mkdir(parents=True, exist_ok=True)
    for old in task.glob('installer-*.exe'):                       # other runs' installers: only stale ones
        try:
            if time.time() - old.stat().st_mtime > 3 * 86400:
                old.unlink()
        except OSError:
            pass
    head_exe = task / ('installer-%s.exe' % ctx['short'])
    shutil.copy2(dist_installer(repo), head_exe)
    ctx['head_exe'], ctx['base_exe'] = head_exe, base_exe
    lines.append('installer %s (%d bytes)' % (head_exe, head_exe.stat().st_size))
    return True, '\n'.join(lines) + '\n' + tail(text, 12), 'full' if not skip else 'editor reused', [str(head_exe), str(base_exe)]


def gate_kit_diff(ctx):
    head_exe, base_exe = ctx.get('head_exe'), ctx.get('base_exe')
    if not head_exe:
        prev = sorted((ctx['out'] / 'task').glob('installer-%s*.exe' % ctx['short'][:10])) or \
            sorted((ctx['out'] / 'task').glob('installer-*.exe'), key=lambda f: f.stat().st_mtime)
        base_exe = ctx['out'] / 'cache' / ('base-' + ctx['base_sha'][:12]) / INSTALLER
        if not prev or not base_exe.is_file():
            return False, 'no installer to compare (the build gate did not produce one)', 'no installers'
        head_exe = prev[-1]
    js = ctx['out'] / 'task' / ('kit-diff-%s.json' % ctx['short'])
    rc, text = run_logged([sys.executable, str(ctx['repo'] / 'tools' / 'kit_diff.py'), str(base_exe), str(head_exe),
                           '--json', str(js)], ctx['repo'], logs_dir(ctx) / 'kit-diff.log', ctx['timeout'])
    if rc not in (0, 1) or not js.is_file():
        return False, text, 'kit_diff failed'
    d = json.loads(js.read_text(encoding='utf-8'))
    changed = ['differs: %s (%s)' % (k, why) for k, why in d['differ']] + \
              ['only in base: %s' % k for k in d['only_a']] + ['only in this branch: %s' % k for k in d['only_b']]
    summary = '%d same, %d differ, %d removed, %d added' % (d['same'], len(d['differ']), len(d['only_a']), len(d['only_b']))
    ctx['kit_changes'] = changed
    return True, text, summary, None, changed


# --- runner -------------------------------------------------------------------------------------------------------
def gates_for(profile):
    want = {'quick': {'quick'}, 'task': {'quick', 'task'}, 'linux': {'linux'}}[profile]
    return [g for g in GATES if want & set(g['profiles'])]


def run_gate(g, ctx, state, cache, force):
    rec = {'name': g['name'], 'status': '', 'seconds': 0.0, 'inputs_hash': '', 'note': '', 'tail': ''}
    missing = [f for f in g.get('requires', []) if not (ctx['repo'] / f).is_file()]
    if missing:
        rec.update(status='skipped', note='not present (%s)' % ', '.join(missing)); return rec
    if '{private}' in g.get('cmd', []) and not ctx['private']:
        rec.update(status='skipped', note='needs --private DIR'); return rec
    extra = ''
    if g['name'] in ('identity', 'diff-check'):
        extra = '%s..%s' % (ctx['base_sha'], ctx['head_sha'])
    elif g['name'] in ('build', 'kit-diff'):
        extra = ctx['base_sha']
    elif '{private}' in g.get('cmd', []):
        r = git(ctx['private'], 'rev-parse', 'HEAD')
        s = git(ctx['private'], 'status', '--porcelain')
        extra = str(ctx['private']) + (r.stdout.strip() if r.returncode == 0 else str(time.time())) + \
            hashlib.sha256(s.stdout.encode()).hexdigest()
    h = inputs_hash(g, state, ctx['code_id'], extra)
    rec['inputs_hash'] = h[:16]
    prev = cache.get(g['name'])
    if (not force and prev and prev.get('hash') == h and prev.get('status') == 'pass'
            and all(Path(a).is_file() for a in prev.get('artifacts') or [])):
        rec.update(status='cached', note='inputs unchanged since the pass of %s' % prev.get('when', '?'),
                   summary=prev.get('summary', ''), changes=prev.get('changes'))
        if prev.get('changes') is not None:
            ctx['kit_changes'] = prev['changes']
        return rec
    if g.get('probe'):
        argv = [a.format(py=sys.executable, out=ctx['out'], work=work_dir(ctx), private=ctx['private'] or '',
                         base=ctx['base']) for a in g['probe']]
        rc, text = run_logged(argv, ctx['repo'], logs_dir(ctx) / (g['name'] + '-probe.log'), 300)
        if rc:
            rec.update(status='skipped', note=last_line(text) or 'probe exit %d' % rc); return rec
    t0 = time.time()
    try:
        if 'fn' in g:
            ctx['timeout'] = g.get('timeout', 1800)
            res = globals()[g['fn']](ctx)
            ok, text = res[0], res[1]
            summary = res[2] if len(res) > 2 else ''
            artifacts = res[3] if len(res) > 3 else None
            changes = res[4] if len(res) > 4 else None
        else:
            argv = [a.format(py=sys.executable, out=ctx['out'], work=work_dir(ctx), private=ctx['private'] or '',
                             base=ctx['base']) for a in g['cmd']]
            rc, text = run_logged(argv, ctx['repo'], logs_dir(ctx) / (g['name'] + '.log'), g.get('timeout', 1800))
            ok, summary, artifacts, changes = rc == 0, ('' if rc == 0 else 'exit %d' % rc), None, None
            if g.get('verdict') == 'suites':
                ok, summary = suites_verdict(rc, text)
    except Exception as e:                                           # a gate that crashes is a failed gate
        ok, text, summary, artifacts, changes = False, '%s: %s' % (type(e).__name__, e), 'error', None, None
    rec.update(status='pass' if ok else 'fail', seconds=round(time.time() - t0, 1), tail=tail(text),
               summary=summary or last_line(text))
    if changes is not None:
        rec['changes'] = changes
    if ok:
        cache[g['name']] = {'hash': h, 'status': 'pass', 'when': time.strftime('%Y-%m-%d %H:%M'),
                            'summary': rec['summary'], 'artifacts': artifacts, 'changes': changes}
    else:
        cache.pop(g['name'], None)
    return rec


def last_line(text):
    lines = [l for l in text.strip().splitlines() if l.strip()]
    return lines[-1][:120] if lines else ''


def write_results(out, res):
    stem = out / ('gate-%s-%s' % (res['profile'], res['short']))
    stem.with_suffix('.json').write_text(json.dumps(res, indent=1), encoding='utf-8')
    md = ['# Gate %s: %s' % (res['profile'], res['result'].upper()), '',
          'Commit %s%s on %s, base %s (%s), %s, wall time %.0f s.' % (
              res['short'], ' with uncommitted changes' if res['dirty'] else '', res['branch'], res['base'],
              res['base_commit'][:10], res['started'], res['wall_s']), '',
          '| Gate | Status | Time (s) | Note |', '|:--|:--|--:|:--|']
    for g in res['gates']:
        note = (g.get('note') or g.get('summary') or '').replace('|', '/')
        md.append('| %s | %s | %.1f | %s |' % (g['name'], g['status'], g['seconds'], note))
    if res.get('kit_changes') is not None:
        md += ['', '## Packed files changed against the base installer', '']
        md += ['- ' + c for c in res['kit_changes']] or ['- none: the payload is identical file for file']
    fails = [g for g in res['gates'] if g['status'] == 'fail']
    for g in fails:
        md += ['', '## %s output (tail)' % g['name'], '', '```', g['tail'], '```']
    stem.with_suffix('.md').write_text('\n'.join(md) + '\n', encoding='utf-8')
    return stem


def run_profile(a, ctx, state, cache, cache_file, res):
    """Every gate of the profile in order; the cache file gets each gate's entry as soon as it ends. The cache is read
    again here, after the worktree lock: a run that waited picks up what the run before it passed."""
    try:
        cache.update(json.loads(Path(cache_file).read_text(encoding='utf-8')))
    except (OSError, ValueError):
        pass
    for g in gates_for(a.profile):
        rec = run_gate(g, ctx, state, cache, a.force)
        res['gates'].append(rec)
        save_cache(cache_file, cache, [g['name']])
        print('  %-16s %-8s %7.1f s  %s' % (g['name'], rec['status'], rec['seconds'],
                                           rec.get('note') or rec.get('summary', '')), flush=True)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if argv and argv[0] == 'features':     # 2.0 feature lanes: switches off by default, switch-off regression (tools/features.py)
        sys.path.insert(0, str(REPO / 'tools'))
        import features
        return features.main(argv[1:])
    if argv and argv[0] == 'compare':      # whole-game A/B comparison of two configurations (tools/compare.py)
        sys.path.insert(0, str(REPO / 'tools'))
        import compare
        return compare.main(argv[1:])
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('profile', choices=['quick', 'task', 'linux', 'rc'])
    ap.add_argument('--base')
    ap.add_argument('--private', help='the private tree, for the leak scan')
    ap.add_argument('--out', help='cache, logs and results (default %%MA2_GATE_OUT%% or %%SystemDrive%%\\MA2Gate)')
    ap.add_argument('--force', action='store_true', help='rerun every gate, ignoring the cache')
    ap.add_argument('--low', action='store_true', help='run the gate commands at below-normal priority')
    a = ap.parse_args(argv)
    global CHILD_FLAGS
    CHILD_FLAGS = HIDDEN | (BELOW_NORMAL if a.low else 0)
    if a.profile == 'rc':
        print('gate rc: not implemented. The 1.x release pipeline owns release gates today. It will run:')
        for step in RC_PLAN:
            print('  - ' + step)
        return 2
    out = Path(a.out) if a.out else default_out()
    if not str(out).isascii() or (os.environ.get('USERNAME') and os.environ['USERNAME'].lower() in str(out).lower()):
        raise SystemExit('--out must be an ASCII path outside your user profile (the build refuses others)')
    out.mkdir(parents=True, exist_ok=True)
    base = a.base or default_base(REPO)
    r = git(REPO, 'merge-base', base, 'HEAD')
    if r.returncode:
        raise SystemExit('base %r: no merge base with HEAD (%s)' % (base, r.stderr.strip()))
    head_sha = git(REPO, 'rev-parse', 'HEAD', check=True).stdout.strip()
    dirty = bool(git(REPO, 'status', '--porcelain').stdout.strip())
    run_dir = out / 'runs' / run_id(REPO, head_sha)
    prune_runs(out)
    ctx = {'repo': REPO, 'out': out, 'base': base, 'base_sha': r.stdout.strip(), 'head_sha': head_sha,
           'short': head_sha[:10] + ('-dirty' if dirty else ''), 'private': Path(a.private) if a.private else None,
           'code_id': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
           'logs': run_dir / 'logs', 'work': run_dir / 'work'}
    ctx['logs'].mkdir(parents=True, exist_ok=True)
    ctx['work'].mkdir(parents=True, exist_ok=True)
    cache_file = out / 'cache' / 'gate-cache.json'
    cache_file.parent.mkdir(parents=True, exist_ok=True)
    try:
        cache = json.loads(cache_file.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        cache = {}
    state = tree_state(REPO)
    res = {'profile': a.profile, 'commit': head_sha, 'short': ctx['short'], 'dirty': dirty,
           'branch': git(REPO, 'rev-parse', '--abbrev-ref', 'HEAD').stdout.strip(), 'base': base,
           'base_commit': ctx['base_sha'], 'started': time.strftime('%Y-%m-%d %H:%M:%S'), 'python': sys.version.split()[0],
           'logs': str(ctx['logs']), 'gates': []}
    t0 = time.time()
    print('gate %s on %s (base %s = %s), out %s, logs %s' % (a.profile, ctx['short'], base, ctx['base_sha'][:10], out,
                                                             ctx['logs']), flush=True)
    wt_lock = out / 'locks' / ('worktree-%s.lock' % hashlib.sha256(str(REPO).lower().encode()).hexdigest()[:16])
    if wt_lock.exists():
        print('  another gate run is using this worktree (its tests/tmp folders are shared): waiting for it', flush=True)
    try:
        with file_lock(wt_lock, timeout=4 * 3600):
            run_profile(a, ctx, state, cache, cache_file, res)
    finally:
        shutil.rmtree(ctx['work'], ignore_errors=True)               # this run's test exes and build folders
    if 'kit_changes' in ctx:
        res['kit_changes'] = ctx['kit_changes']
    res['wall_s'] = round(time.time() - t0, 1)
    res['result'] = 'fail' if any(g['status'] == 'fail' for g in res['gates']) else 'pass'
    stem = write_results(out, res)
    for c in res.get('kit_changes') or []:
        print('    ' + c)
    print('%s in %.0f s -> %s.json / .md' % (res['result'].upper(), res['wall_s'], stem))
    return 0 if res['result'] == 'pass' else 1


if __name__ == '__main__':
    sys.exit(main())
