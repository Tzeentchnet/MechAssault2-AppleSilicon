r"""1.2.2: the shader seed (pc_assets\shader-seed.pack), made at install time from the player's own disc.

The game builds a GPU shader the first time it draws with a new guest program (nv2a_gpu_d3d11.c: vertex programs that the
game composes at draw time, register-combiner pixel programs); on a weak PC that is 100-1000 ms per shader and shows as a
hitch, worst at the first explosions. The seed holds those shaders already built, keyed exactly like the shader cache
(nv2a_shader_cache.c: FNV-1a of the HLSL source, entry point and profile; source length; stage), so the game takes them
instead of building them.

Nothing of the game is in this file or the installer: the shaders are found by the game's own code, playing on the
player's own disc. The step, inside a hard wall-clock budget (default 5 minutes; a partial seed is a good seed):
  1. harvest: the installed game is started ONCE, hidden (no window, no sound, CREATE_NO_WINDOW, below-normal priority), with
     its own save, settings, shader-cache and LOCALAPPDATA folders in the work folder: "--seed-harvest-mission 0
     --seed-harvest-all" (ma2_scenario.c) walks every campaign entry and then every multiplayer map that the game itself
     lists, draws what each level holds and sets off its effects. RECOMP_SHADER_HARVEST makes it write the source of every
     shader it asks for. After a crash or a stall it is started once more, from the next level; a shown window stops it;
  2. while it runs, every new source's key is checked against its file name (the key the runtime will look up) and the
     source is built on below-normal threads with the compiler call the game makes (d3dcompiler_47, D3DCompile,
     OPTIMIZATION_LEVEL3; under Wine the same source rewrite as the runtime's wine_hlsl_fixup). The harvest stops early
     enough for the backlog to finish inside the budget;
  3. shader-seed.pack ("NV2ASED1") and shader-levels.txt (each level's shaders, for "Pre-create shaders") are written
     through .tmp files, with shader-seed.json (what it was made from).
Fail-safe: any error, a cancel or a time-out leaves the game as it was without a seed (or with the shaders made so far);
make_seed never raises. RECOMP_SHADER_SEED=0 makes the game ignore the seed.
"""
import ctypes, hashlib, json, os, queue, re, struct, subprocess, sys, threading, time
from pathlib import Path

SEED = 'shader-seed.pack'
LEVELS = 'shader-levels.txt'
INFO = 'shader-seed.json'
SEED_SCHEMA = 1
# The runtime files whose code makes the HLSL text (and so the keys): a change to any of them makes a kept seed stale.
TRANSLATOR_FILES = ('nv2a_gpu.hlsl', 'nv2a_gpu_vsh.c', 'nv2a_gpu_vsh.h', 'nv2a_gpu_d3d11.c', 'nv2a_shader_cache.c', 'nv2a_combiner.c')
FNV_OFFSET, FNV_PRIME = 14695981039346656037, 1099511628211
NAME = re.compile(r'^v2-([0-9A-F]{16})-(\d+)-o3\.(vsc|psc)$')
SRC_MAGIC = b'NV2ASRC1 '
D3DCOMPILE_OPTIMIZATION_LEVEL3 = 1 << 15
CREATE_NO_WINDOW = 0x08000000
BELOW_NORMAL_PRIORITY_CLASS = 0x00004000
# The harvest launch (ma2_scenario.c --harvest-*): s per level at most, s in play at least, s with no new shader that ends a
# level, the floor on multiplayer maps, how long a cutscene may play; restarts after a crash; s to the first level; s
# with no new level that count as a stall.
DEFAULTS = {'mode': 'TeamDestruction', 'bots': '4v4', 'seconds': 30, 'min': 3, 'quiet': 3, 'map_min': 10, 'cine': 8,
            'tour': 2.5, 'retries': 1, 'boot_timeout': 150, 'stall': 120}


def fnv1a(data, h=FNV_OFFSET):
    for b in data:
        h = ((h ^ b) * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def key_of(source, entry, profile):
    """(hash, length, kind) as nv2a_shader_cache.c shader_path names it: FNV-1a over the source, the entry, the profile."""
    h = fnv1a(profile.encode('ascii'), fnv1a(entry.encode('ascii'), fnv1a(source)))
    return h, len(source), 1 if profile.startswith('p') else 0


def cache_name(key):
    h, length, kind = key
    return 'v2-%016X-%d-o3.%s' % (h, length, 'psc' if kind else 'vsc')


def parse_name(name):
    m = NAME.match(name)
    return (int(m.group(1), 16), int(m.group(2)), 1 if m.group(3) == 'psc' else 0) if m else None


def read_source(path):
    """A harvested source file (<cache name>.src): (key, entry, profile, source), or None when it is not one or its key does
    not match its name (then the runtime would never look it up)."""
    path = Path(path)
    if not path.name.endswith('.src'): return None
    key = parse_name(path.name[:-4])
    if not key: return None
    data = path.read_bytes()
    nl = data.find(b'\n')
    if not data.startswith(SRC_MAGIC) or nl < 0: return None
    head = data[len(SRC_MAGIC):nl].decode('ascii', 'replace').split()
    if len(head) != 2: return None
    entry, profile = head
    if not re.match(r'^[A-Za-z_][A-Za-z0-9_]{0,30}$', entry) or profile not in ('vs_5_0', 'ps_5_0'): return None
    source = data[nl + 1:]
    return (key, entry, profile, source) if key_of(source, entry, profile) == key else None


# -- the compiler: the same call the game makes (nv2a_shader_compile_blocking)
WINE_FROM, WINE_TO = b'isinf(distance)', b'((asuint(distance)&0x7FFFFFFFu)==0x7F800000u)'


def under_wine():
    try:
        nt = ctypes.WinDLL('ntdll')
        return hasattr(nt, 'wine_get_version')
    except Exception:
        return False


def wine_fixup(source):
    """nv2a_shader_cache.c wine_hlsl_fixup: Wine's builtin compiler cannot take isinf(); the key stays the original source."""
    return source.replace(WINE_FROM, WINE_TO)


class Blob(ctypes.Structure):
    pass


class Compiler:
    """D3DCompile from d3dcompiler_47.dll: the copy in the game folder when there is one (as the game loads it), else the
    system's (Windows 10/11 ship it; Wine/Proton have their own)."""
    def __init__(self, game_dir=None):
        self.dll = None
        tried = []
        for cand in ([str(Path(game_dir) / 'd3dcompiler_47.dll')] if game_dir else []) + ['d3dcompiler_47.dll']:
            if cand != 'd3dcompiler_47.dll' and not os.path.isfile(cand): continue
            try:
                self.dll = ctypes.WinDLL(cand); self.where = cand; break
            except OSError as e:
                tried.append('%s: %s' % (cand, e))
        if not self.dll: raise OSError('d3dcompiler_47.dll could not be loaded (%s)' % '; '.join(tried))
        f = self.dll.D3DCompile
        f.restype = ctypes.c_long
        f.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_char_p,
                      ctypes.c_char_p, ctypes.c_uint, ctypes.c_uint, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p)]
        self.compile_fn = f
        self.wine = under_wine()

    @staticmethod
    def _blob_bytes(ptr):
        vt = ctypes.cast(ctypes.c_void_p.from_address(ptr).value, ctypes.POINTER(ctypes.c_void_p))
        get_ptr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vt[3])
        get_size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vt[4])
        release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vt[2])
        try:
            return ctypes.string_at(get_ptr(ptr), get_size(ptr))
        finally:
            release(ptr)

    def compile(self, source, entry, profile):
        """DXBC bytes, or None (with the compiler's message) when it does not compile."""
        text = wine_fixup(source) if self.wine else source
        code, errors = ctypes.c_void_p(), ctypes.c_void_p()
        buf = ctypes.create_string_buffer(text, len(text))
        hr = self.compile_fn(buf, len(text), b'nv2a_guest.hlsl', None, None, entry.encode('ascii'), profile.encode('ascii'),
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, ctypes.byref(code), ctypes.byref(errors))
        msg = self._blob_bytes(errors.value).decode('ascii', 'replace') if errors.value else ''
        out = self._blob_bytes(code.value) if code.value else None
        if hr < 0 or not out: return None, msg or ('error %08X' % (hr & 0xFFFFFFFF))
        return out, msg


def valid_dxbc(data):
    return len(data) >= 32 and data[:4] == b'DXBC'


# -- the pack (nv2a_shader_cache.c open_seed)
def write_pack(path, entries):
    """entries: {key: dxbc}. Sorted by (hash, length, kind) for the runtime's binary search; written through a .tmp."""
    keys = sorted(entries)
    offset = 16 + 24 * len(keys)
    index, blobs = [], []
    for k in keys:
        data = entries[k]
        index.append(struct.pack('<QIIII', k[0], k[1], k[2], offset, len(data)))
        blobs.append(data); offset += len(data)
    path = Path(path); tmp = path.with_name(path.name + '.tmp')
    with open(tmp, 'wb') as f:
        f.write(b'NV2ASED1' + struct.pack('<II', len(keys), 0))
        f.write(b''.join(index)); f.write(b''.join(blobs))
    tmp.replace(path)
    return offset


def read_pack(path):
    """{key: dxbc} of a seed pack (empty when it is not one)."""
    d = Path(path).read_bytes()
    if len(d) < 16 or d[:8] != b'NV2ASED1': return {}
    n = struct.unpack_from('<I', d, 8)[0]
    if 16 + 24 * n > len(d): return {}
    out = {}
    for i in range(n):
        h, length, kind, off, size = struct.unpack_from('<QIIII', d, 16 + 24 * i)
        if off + size <= len(d): out[(h, length, kind)] = d[off:off + size]
    return out


def level_lines(levels_dir, keys):
    """pc_assets\\shader-levels.txt ("LEVEL HASH LENGTH KIND") from the harvest cache's levels\\<level>.txt, only keys in the seed."""
    out = []
    for f in sorted(Path(levels_dir).glob('*.txt')) if Path(levels_dir).is_dir() else []:
        if not re.match(r'^[0-9A-F]{8}$', f.stem): continue
        seen = set()
        for line in f.read_text(encoding='ascii', errors='replace').splitlines():
            p = line.split()
            if len(p) != 3: continue
            try: k = (int(p[0], 16), int(p[1]), 1 if p[2] != '0' else 0)
            except ValueError: continue
            if k in keys and k not in seen:
                seen.add(k); out.append('%s %016X %d %d' % (f.stem, k[0], k[1], k[2]))
    return out


def fingerprint(kernel_dir):
    """SHA-256 over the runtime files that make the HLSL (TRANSLATOR_FILES), or None when they are not there."""
    h = hashlib.sha256()
    for n in TRANSLATOR_FILES:
        p = Path(kernel_dir) / n
        if not p.is_file(): return None
        h.update(n.encode() + b'\0' + p.read_bytes() + b'\0')
    return h.hexdigest()


# -- the harvest: one hidden launch of the installed game walks every level the disc holds
LEVEL_LOAD = re.compile(r"\[SEED-HARVEST\] level load (\d+): '([^']*)' \((mission|map) (-?\d+)\)")
ALL_DONE = '[SEED-HARVEST] all done'
FAULT = re.compile(r"^\[CRASH\]|^\[HANG\] no frame|out of memory")


def visible_windows(pid):
    """Visible top-level windows of process `pid` (Windows; [] elsewhere or on any error)."""
    if os.name != 'nt' or not pid: return []
    try:
        user32 = ctypes.windll.user32
        found = []
        proto = ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)

        def cb(hwnd, lparam):
            owner = ctypes.c_ulong()
            user32.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(owner))
            if owner.value == pid and user32.IsWindowVisible(ctypes.c_void_p(hwnd)):
                name = ctypes.create_unicode_buffer(128)
                user32.GetClassNameW(ctypes.c_void_p(hwnd), name, 128)
                found.append(name.value)
            return 1
        user32.EnumWindows(proto(cb), None)
        return found
    except Exception:
        return []


class Harvest:
    """The hidden harvest. The installed game is started (no window, no sound, CREATE_NO_WINDOW, below-normal priority, its own
    save, settings, shader-cache and LOCALAPPDATA folders under `work`) with "--seed-harvest-mission 0 --seed-harvest-all":
    ma2_scenario.c walks every campaign entry and then every multiplayer map the game itself lists, draws what each level
    holds, sets off its effects, and writes the source of every shader it asks for (RECOMP_SHADER_HARVEST; with
    RECOMP_SHADER_HARVEST_ONLY nothing is built or shown). After a crash, a hang or a stall it is started once more, from the
    level after the one it failed in. It stops at stop_at() (a clock time that the caller moves as the build backlog grows).
    launch(cmd, env, cwd, log_file) -> Popen-like (tests pass their own); windows(pid) -> visible window class names."""
    def __init__(self, exe, work, log=print, cancelled=lambda: False, opts=None, launch=None, clock=time.monotonic,
                 sleep=time.sleep, windows=None, tick=lambda: None):
        self.exe, self.work = Path(exe), Path(work)
        self.log, self.cancelled, self.tick = log, cancelled, tick
        self.opts = dict(DEFAULTS); self.opts.update(opts or {})
        self.launch = launch or self._popen
        self.windows = windows or visible_windows
        self.clock, self.sleep = clock, sleep
        self.src, self.cache = self.work / 'src', self.work / 'cache'
        self.levels = 0              # level loads seen, every launch
        self.names = []
        self.where = None            # (kind, index) of the last level loaded
        self.done = False            # the game said "all done"
        self.shown = False           # a window was shown: stop, and no seed
        self.ends = []               # why each launch ended

    @staticmethod
    def _popen(cmd, env, cwd, log_file):
        si = None
        if os.name == 'nt':
            si = subprocess.STARTUPINFO()
            si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
            si.wShowWindow = 0      # SW_HIDE: the first ShowWindow call the game makes is a hide as well
        return subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=log_file,
                                creationflags=CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, startupinfo=si)

    def env(self):
        w = self.work
        for d in ('saves', 'scenarios', 'localappdata', 'crash', 'src', 'cache'): (w / d).mkdir(parents=True, exist_ok=True)
        ini = w / 'pc_settings.ini'
        ini.write_text('[Display]\nWindowWidth=640\nWindowHeight=480\nFullscreen=0\nVSync=0\nFrameLimit=60\nShowFPS=0\n'
                       'PreloadShaders=0\nTextureQuality=0\nFMVQuality=0\n', encoding='ascii')
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith('RECOMP_')}
        env.update(RECOMP_FB_HIDDEN='1', RECOMP_AUDIO_SILENT='1', RECOMP_EXIT_ON_CLOSE='1', RECOMP_QUICK_TEST='1',
                   RECOMP_WINDOW_WIDTH='640', RECOMP_WINDOW_HEIGHT='480', RECOMP_PC_SETTINGS_INI=str(ini),
                   RECOMP_SAVE_DIR=str(w / 'saves'), RECOMP_SCENARIO_DIR=str(w / 'scenarios'), RECOMP_CRASH_DIR=str(w / 'crash'),
                   RECOMP_SHADER_SEED='0', RECOMP_SHADER_CACHE_DIR=str(self.cache), RECOMP_SHADER_HARVEST=str(self.src),
                   RECOMP_SHADER_HARVEST_ONLY='1', RECOMP_PACK_LEVEL_HOLD='0', RECOMP_SHADER_PRELOAD='0',
                   RECOMP_SEED_HARVEST_TOUR=str(self.opts['tour']), RECOMP_BOT_JET_SHOW='1',
                   LOCALAPPDATA=str(w / 'localappdata'))
        return env

    def cmd(self, kind, index, seconds_left):
        o = self.opts
        c = [str(self.exe)]
        c += ['--seed-harvest-mission', str(index), '--seed-harvest-all'] if kind == 'mission' else ['--seed-harvest', str(index)]
        c += ['--harvest-seconds', str(o['seconds']), '--harvest-min', str(o['min']), '--harvest-quiet', str(o['quiet']),
              '--harvest-map-min', str(o['map_min']), '--harvest-cine', str(o['cine'])]
        if seconds_left >= 10: c += ['--harvest-budget', str(int(min(seconds_left, 36000)))]   # the game stops itself too
        return c + ['--mode', o['mode'], '--bots', o['bots'], '--quick-test']

    def launch_once(self, kind, index, stop_at, n):
        """One launch from (kind, index). Returns why it ended: 'all done', 'time', 'cancelled', 'window: ...', 'fault: ...',
        'stalled', 'no level' or 'exit <code>'."""
        o = self.opts
        logp = self.work / ('harvest-%d.log' % n)
        t0 = self.clock(); last = t0; loads = 0; got_all = False; fault = ''; end = ''; all_at = None
        with open(logp, 'wb') as lf:
            proc = self.launch(self.cmd(kind, index, stop_at() - t0 - 15), self.env(), str(self.exe.parent), lf)
            pid = getattr(proc, 'pid', 0)
            pos, read_at = 0, -1.0
            try:
                while True:
                    code = proc.poll()
                    shown = self.windows(pid) if code is None else []
                    if shown:                     # never a window: stop, and no seed from this
                        self.shown = True; end = 'window: %s' % ', '.join(shown[:3]); break
                    now = self.clock()
                    if code is not None or now - read_at >= 0.25:
                        read_at = now
                        data = logp.read_bytes()[pos:] if logp.is_file() else b''
                        cut = data.rfind(b'\n')
                        if cut >= 0:
                            for line in data[:cut].decode('utf-8', 'replace').splitlines():
                                m = LEVEL_LOAD.search(line)
                                if m:
                                    loads += 1; self.levels += 1; last = now
                                    self.where = (m.group(3), int(m.group(4))); self.names.append(m.group(2))
                                elif ALL_DONE in line:
                                    got_all = 'time' if 'budget' in line else 'all done'; all_at = all_at or now   # its own budget: a part
                                elif not fault and FAULT.search(line):
                                    fault = line.strip()[:160]
                            pos += cut + 1
                    if code is not None:
                        end = got_all if got_all else 'fault: ' + fault if fault else 'no level' if not loads else 'exit %s' % code
                        break
                    if fault: end = 'fault: ' + fault; break
                    if got_all and now - all_at > 20: end = got_all; break     # it said so; closing is not needed
                    if self.cancelled(): end = 'cancelled'; break
                    if now >= stop_at(): end = 'time'; break
                    if now - last > (o['boot_timeout'] if not loads else o['stall']): end = 'stalled' if loads else 'no level'; break
                    self.tick()
                    self.sleep(0.1)
            finally:
                if proc.poll() is None:          # only the process this step started
                    try: proc.kill()
                    except OSError: pass
                    try: proc.wait(30)
                    except Exception: pass
        self.log('  shaders: harvest launch %d (%s %d): %s after %.0f s, %d level(s)' % (n, kind, index, end, self.clock() - t0, loads))
        return end

    def run(self, stop_at):
        kind, index = 'mission', 0
        for n in range(1, 2 + max(0, int(self.opts['retries']))):
            end = self.launch_once(kind, index, stop_at, n)
            self.ends.append(end)
            if end == 'all done': self.done = True
            if end in ('all done', 'time', 'cancelled') or end.startswith('window'): break
            if not self.where or stop_at() - self.clock() < 60: break
            kind, index = self.where[0], self.where[1] + 1      # on from the level after the one it failed in
        return self


class Builder:
    """Builds harvested sources while the harvest runs and after it, on `workers` threads below normal priority (ctypes
    releases the GIL during D3DCompile); at most `limit` at once while the game still runs. {key: dxbc} in self.out."""
    def __init__(self, src_dir, cache_dir, compiler, workers, limit, clock=time.monotonic):
        self.src, self.cache, self.compiler, self.clock = Path(src_dir), Path(cache_dir), compiler, clock
        self.out, self.seen, self.unread = {}, set(), {}
        self.found = self.failed = self.bad = 0
        self.spent, self.count = 0.0, 0
        self.q = queue.Queue()
        self.cv = threading.Condition()
        self.active, self.limit, self.stop = 0, max(1, limit), False
        self.threads = [threading.Thread(target=self._worker, daemon=True) for _ in range(max(1, workers))]
        for t in self.threads: t.start()

    def scan(self, final=False):
        for f in sorted(self.src.glob('*.src')) if self.src.is_dir() else []:
            if f.name in self.seen: continue
            try: r = read_source(f)
            except OSError: r = None
            if not r:                                 # the game may still be writing it: again on the next scan
                if final: self.seen.add(f.name); self.bad += 1
                continue
            self.seen.add(f.name); self.found += 1
            c = self.cache / cache_name(r[0])
            try:
                if c.is_file():
                    data = c.read_bytes()
                    if valid_dxbc(data):
                        with self.cv: self.out[r[0]] = data
                        continue
            except OSError: pass
            self.q.put(r)

    def set_limit(self, n):
        with self.cv: self.limit = max(1, n); self.cv.notify_all()

    def _worker(self):
        if os.name == 'nt':
            try: ctypes.windll.kernel32.SetThreadPriority(ctypes.windll.kernel32.GetCurrentThread(), -1)  # BELOW_NORMAL
            except Exception: pass
        while True:
            r = self.q.get()
            if r is None: return
            with self.cv:
                while self.active >= self.limit and not self.stop: self.cv.wait(0.5)
                if self.stop: continue
                self.active += 1
            t = self.clock()
            try: data, _ = self.compiler.compile(r[3], r[1], r[2])
            except Exception: data = None
            with self.cv:
                self.active -= 1; self.spent += self.clock() - t; self.count += 1
                if data and valid_dxbc(data): self.out[r[0]] = data
                else: self.failed += 1
                self.cv.notify_all()

    def backlog(self):
        with self.cv: return self.q.qsize() + self.active

    def tail(self, workers):
        """Seconds the backlog still needs on `workers` threads (0.5 s a shader until there are timings)."""
        per = self.spent / self.count if self.count >= 5 else 0.5
        return self.backlog() * per / max(1, workers)

    def built(self):
        with self.cv: return len(self.out)

    def close(self, deadline, sleep=time.sleep):
        """Last scan, then build until the backlog is empty or the deadline; what is left is dropped. Returns self.out."""
        self.scan(final=True)
        self.set_limit(len(self.threads))
        while self.backlog() and self.clock() < deadline: sleep(0.1)
        with self.cv: self.stop = True; self.cv.notify_all()
        for _ in self.threads: self.q.put(None)
        for t in self.threads: t.join(5)
        with self.cv: return dict(self.out)


def workers_for(cpus=None):
    cpus = cpus or os.cpu_count() or 2
    return max(1, min(16, cpus - 1))


def clock_text(s):
    s = max(0, int(s + 0.5))
    return '%d:%02d' % (s // 60, s % 60)


def make_seed(dest, work, kernel_dir, log=print, status=lambda t: None, cancelled=lambda: False, opts=None, keep=None,
              launch=None, compiler=None, budget=300, clock=time.monotonic, sleep=time.sleep, windows=None):
    """The whole step, in at most `budget` seconds of wall clock (a partial seed is a good seed). dest = the install folder
    (the game, pc_assets, game_files); work = an empty folder for this step; kernel_dir = the kit's runtime kernel sources
    (fingerprint); keep = a folder holding the previous install's seed files (an update keeps a seed still valid for this
    game). Returns {'ok', 'shaders', 'reused', 'why', 'seconds'}. Never raises."""
    t0 = clock()
    deadline = t0 + max(30, budget)
    dest, work = Path(dest), Path(work)
    out = dest / 'pc_assets'
    files = [out / SEED, out / LEVELS, out / INFO]
    res = {'ok': False, 'shaders': 0, 'reused': False, 'why': ''}

    def clear():
        for f in files + [f.with_name(f.name + '.tmp') for f in files] + [out / (SEED + '.part')]:
            try:
                if f.exists(): f.unlink()
            except OSError: pass
    builder = None
    try:
        exe = dest / 'MechAssault 2.exe'
        xbe = dest / 'game_files' / 'ma2.xbe'
        if not exe.is_file() or not out.is_dir() or not xbe.is_file():
            res['why'] = 'the game is not installed'; return res
        fp = fingerprint(kernel_dir)
        disc = hashlib.sha256(xbe.read_bytes()).hexdigest()
        info = {'schema': SEED_SCHEMA, 'translator': fp, 'xbe_sha256': disc}
        if keep and fp:                                 # an update: the previous seed, when it was made for this translator and disc
            k = Path(keep)
            try:
                old = json.loads((k / INFO).read_text(encoding='utf-8')) if (k / INFO).is_file() else {}
            except (OSError, ValueError):
                old = {}
            if all(old.get(x) == info[x] for x in info) and (k / SEED).is_file() and read_pack(k / SEED):
                clear()
                for f in (SEED, LEVELS, INFO):
                    if (k / f).is_file(): (out / (f + '.tmp')).write_bytes((k / f).read_bytes()); (out / (f + '.tmp')).replace(out / f)
                res.update(ok=True, reused=True, shaders=len(read_pack(out / SEED)), why='kept from the previous install')
                log('  shaders: the previous install\'s seed is still valid for this game (%d shaders); kept' % res['shaders'])
                return res
        clear()
        if os.environ.get('MA2_SHADER_SEED', '1') == '0':
            res['why'] = 'switched off (MA2_SHADER_SEED=0)'; return res
        if not fp:
            res['why'] = 'the runtime sources are not in the kit'; return res
        work.mkdir(parents=True, exist_ok=True)
        compiler = compiler or Compiler(dest)
        o = dict(DEFAULTS); o.update(opts or {})
        cpus = o.get('cpus') or os.cpu_count() or 2
        workers = workers_for(cpus)
        builder = Builder(work / 'src', work / 'cache', compiler, workers, max(1, cpus // 2), clock=clock)
        shown_at = [-1.0]

        def tick():
            now = clock()
            if now - shown_at[0] >= 1.0:
                shown_at[0] = now
                builder.scan()
                status('Building shaders ahead of time: %d found, %d built, %s left' % (
                    builder.found, builder.built(), clock_text(deadline - now)))

        def stop_at():           # leave the time the backlog needs (on every thread once the game is closed), and 10 s to pack
            return deadline - 10 - builder.tail(workers)
        log('  shaders: finding and building the game\'s shaders, at most %s (%d build thread(s))' % (clock_text(deadline - t0), workers))
        h = Harvest(exe, work, log=log, cancelled=cancelled, opts=o, launch=launch, clock=clock, sleep=sleep, windows=windows,
                    tick=tick).run(stop_at)
        if h.shown:
            res['why'] = 'a harvest launch showed a window'; return res
        if cancelled():
            res['why'] = 'cancelled'; return res
        if not h.levels:
            res['why'] = 'the game did not reach a level (%s)' % '; '.join(h.ends or ['no launch']); return res
        status('Building shaders ahead of time: %d found, %d built, %s left' % (builder.found, builder.built(), clock_text(deadline - clock())))
        entries = builder.close(deadline - 5, sleep=sleep)
        left = builder.backlog()
        log('  shaders: %d found in %d level(s) (%s), %d built, %d did not build, %d unreadable, %d not built in time' % (
            builder.found, h.levels, 'every level' if h.done else 'stopped: ' + '; '.join(h.ends), len(entries), builder.failed,
            builder.bad, left))
        if cancelled():
            res['why'] = 'cancelled'; return res
        if not entries:
            res['why'] = 'no shaders were built'; return res
        size = write_pack(out / (SEED + '.part'), entries)
        if not read_pack(out / (SEED + '.part')):
            raise ValueError('the written seed does not read back')
        lines = level_lines(work / 'cache' / 'levels', set(entries))
        (out / (LEVELS + '.tmp')).write_text(''.join(l + '\n' for l in lines), encoding='ascii')
        info.update(shaders=len(entries), levels=h.levels, complete=h.done, ends=h.ends, budget=int(budget),
                    made=time.strftime('%Y-%m-%dT%H:%M:%S'))
        (out / (INFO + '.tmp')).write_text(json.dumps(info, indent=1), encoding='utf-8')
        (out / (SEED + '.part')).replace(out / SEED)
        (out / (LEVELS + '.tmp')).replace(out / LEVELS)
        (out / (INFO + '.tmp')).replace(out / INFO)
        res.update(ok=True, shaders=len(entries), why='made' if h.done else 'made (part: %s)' % h.ends[-1])
        log('  shaders: %s, %d shaders (%.1f MB), %d level list entries, %.0f s' % (SEED, len(entries), size / 1e6, len(lines), clock() - t0))
        return res
    except Exception as e:
        res['why'] = '%s: %s' % (type(e).__name__, e)
        clear()
        return res
    finally:
        if builder is not None and not builder.stop:
            with builder.cv: builder.stop = True; builder.cv.notify_all()
            for _ in builder.threads: builder.q.put(None)
        res['seconds'] = round(clock() - t0, 1)


if __name__ == '__main__':
    # maintainers: python shader_seed.py <install folder> <work folder> <kit kernel folder> [budget seconds] [cpus]
    # cpus (timing only, a weak-PC model): this process and the game it starts keep to the first <cpus> logical CPUs.
    b = int(sys.argv[4]) if len(sys.argv) > 4 else 300
    n = int(sys.argv[5]) if len(sys.argv) > 5 else 0
    if n > 0 and os.name == 'nt':
        import ctypes
        k32 = ctypes.WinDLL('kernel32', use_last_error=True)
        k32.GetCurrentProcess.restype = ctypes.c_void_p
        k32.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        if not k32.SetProcessAffinityMask(k32.GetCurrentProcess(), (1 << n) - 1):
            sys.exit('SetProcessAffinityMask failed: %d' % ctypes.get_last_error())
        print('    timing: %d logical CPU(s) for this step and the game' % n)
    t0 = time.monotonic()
    r = make_seed(sys.argv[1], sys.argv[2], sys.argv[3], budget=b, status=lambda t: print('   ', t, flush=True),
                  log=lambda t: print('%7.1f %s' % (time.monotonic() - t0, t), flush=True), opts={'cpus': n} if n > 0 else None)
    print(r, flush=True)
