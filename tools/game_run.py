"""Run the installed game hidden, for test tools: one launch, its live commands, its log, its quit.

    from game_run import Game
    g = Game(game_dir, run_dir, locks=LOCK_DIR, env={'RECOMP_AFFINITY': '55'}).launch(['--quick-test', ...])
    g.wait_line('quick test: in the match/mission', 180)
    g.key('w', 'down'); ...; g.quit()

The launch is the one the developer tools use (the MCP game tools): the window stays hidden (RECOMP_FB_HIDDEN), the
game is driven through its live command file (RECOMP_UI_LIVE: key=, click=, mouse=, close), the audio device gets
silence (RECOMP_AUDIO_SILENT; the sound is still produced and submitted, so underruns still count), stderr goes to
<run>/stderr.txt and the settings file, the saves and the scenario folder are the run's own. On top of that every
per-user folder the game writes (LOCALAPPDATA: logs, bot recordings, shader and navigation caches; TEMP) is
redirected to a folder you give, so a test never touches the player's own data.

Every game holds a machine-wide slot: a file game.lock.N (N < SLOTS) in the lock folder, created exclusively and
holding the game's process id. A slot whose process is gone is reclaimed; a live one is never taken: the launch
waits for a free slot. Point every tool on the machine at the same lock folder (--locks or MA2_GAME_LOCKS).
Only the process this module started is ever stopped.
"""
import glob, os, re, shutil, subprocess, sys, time
from pathlib import Path

WIN = os.name == 'nt'
HIDDEN = 0x08000000 if WIN else 0            # CREATE_NO_WINDOW (only for console helpers; the game hides itself)
BELOW_NORMAL = 0x00004000 if WIN else 0      # BELOW_NORMAL_PRIORITY_CLASS
SLOTS = 2                                     # at most two games on one machine
EXE = 'MechAssault 2.exe'

# The settings a test launch starts from (the window size and the frame limit are filled in).
SETTINGS = """[Display]
WindowWidth={w}
WindowHeight={h}
Fullscreen=0
PreserveAspect=1
SmoothScaling=1
VSync=0
FrameLimit={fps}
ShowFPS=0
DrawDistance=100
TextureQuality=1
FMVQuality=1

[Input]
Keyboard=1
KeyboardLayout=pc
MouseAim=1
MouseSensitivity=30
InvertY=0

[Audio]
Enabled=1
Volume=100

[Bots]
Skill=1
AutoBalance=1
BotRecorder=1
"""

_VK = {'enter': 13, 'return': 13, 'escape': 27, 'esc': 27, 'space': 32, 'tab': 9, 'backspace': 8, 'left': 37, 'up': 38,
       'right': 39, 'down': 40, 'shift': 16, 'ctrl': 17, 'alt': 18, 'delete': 46, 'home': 36, 'end': 35, 'pageup': 33,
       'pagedown': 34}


def vk(key):
    """Virtual-key code of a key name: letters, digits, Enter, Escape, Space, Tab, arrows, F1-F12 or a VK number."""
    k = str(key).strip().lower()
    if k.isdigit() and len(k) > 1:
        return int(k)
    if len(k) == 1 and (k.isalpha() or k.isdigit()):
        return ord(k.upper())
    if k in _VK:
        return _VK[k]
    m = re.fullmatch(r'f(\d{1,2})', k)
    if m:
        return 111 + int(m.group(1))
    raise ValueError('unknown key %r' % key)


def alive(pid):
    if not WIN:
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False
    out = subprocess.run(['tasklist', '/FI', 'PID eq %d' % pid, '/NH'], capture_output=True, text=True,
                         creationflags=HIDDEN).stdout
    return str(pid) in out


def lock_dir(locks=None):
    d = locks or os.environ.get('MA2_GAME_LOCKS')
    if not d:
        raise SystemExit('no game lock folder: pass --locks DIR or set MA2_GAME_LOCKS (the folder every game launcher '
                         'on this machine shares, so at most %d games run at once)' % SLOTS)
    return Path(d)


def take_slot(locks, pid, wait=3600, say=None):
    """Create game.lock.N exclusively; reclaim a slot whose holder is gone; wait (never steal) otherwise."""
    slots = [Path(locks) / ('game.lock.%d' % i) for i in range(SLOTS)]
    end = time.monotonic() + wait
    told = False
    while time.monotonic() < end:
        for lock in slots:
            try:
                fd = os.open(str(lock), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
                os.write(fd, str(pid).encode())
                os.close(fd)
                return lock
            except FileExistsError:
                try:
                    holder = int(lock.read_text().strip() or 0)
                except (OSError, ValueError):
                    holder = 0
                if holder and not alive(holder):
                    try:
                        lock.unlink()
                    except OSError:
                        pass
        if say and not told:
            say('waiting for a free game slot (%d games run on this machine)' % SLOTS)
            told = True
        time.sleep(2)
    raise RuntimeError('no free game slot after %d s' % wait)


class Game:
    def __init__(self, game_dir, run_dir, locks=None, env=None, user_dir=None, saves=None, exe=EXE, width=1280,
                 height=960, frame_limit=144, shots_ms=0, low=False, settings=None, say=None):
        self.game_dir = Path(game_dir).resolve()
        self.run = Path(run_dir)
        self.locks = lock_dir(locks)
        self.extra = {str(k): str(v) for k, v in (env or {}).items()}
        self.user = Path(user_dir) if user_dir else self.run / 'user'
        self.saves = Path(saves) if saves else self.run / 'saves'
        self.exe, self.width, self.height, self.fps, self.shots_ms = exe, width, height, frame_limit, shots_ms
        self.low, self.settings, self.say = low, settings, say
        self.proc = self.lock = self.err = None
        self.log = self.run / 'stderr.txt'
        self.live = self.run / 'commands.txt'

    def environment(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith('RECOMP_')}
        appdata, temp = self.user / 'appdata', self.user / 'temp'
        for d in (appdata, temp, self.saves, self.run / 'scenarios', self.run / 'crash'):
            d.mkdir(parents=True, exist_ok=True)
        env.update(LOCALAPPDATA=str(appdata), TEMP=str(temp), TMP=str(temp))
        env.update(RECOMP_PC_SETTINGS_INI=str(self.run / 'pc_settings.ini'), RECOMP_UI_LIVE=str(self.live),
                   RECOMP_FB_HIDDEN='1', RECOMP_AUDIO_SILENT='1', RECOMP_MENU_TRACE='1', RECOMP_EXIT_ON_CLOSE='1',
                   RECOMP_WINDOW_WIDTH=str(self.width), RECOMP_WINDOW_HEIGHT=str(self.height),
                   RECOMP_SCENARIO_DIR=str(self.run / 'scenarios'), RECOMP_SAVE_DIR=str(self.saves),
                   RECOMP_CRASH_DIR=str(self.run / 'crash'))
        if self.shots_ms:
            env.update(RECOMP_PC_UI_DUMP=str(self.run / 'shots' / 'shot'), RECOMP_PC_UI_DUMP_ALWAYS='1',
                       RECOMP_PC_UI_DUMP_INTERVAL_MS=str(self.shots_ms))
            (self.run / 'shots').mkdir(parents=True, exist_ok=True)
        env.update({k: v for k, v in self.extra.items() if k.startswith('RECOMP_')})
        return env

    def launch(self, args=(), scenario=None):
        shutil.rmtree(self.run, ignore_errors=True)
        self.run.mkdir(parents=True)
        text = self.settings or SETTINGS.format(w=self.width, h=self.height, fps=self.fps)
        (self.run / 'pc_settings.ini').write_text(text, encoding='utf-8')
        self.live.write_text('')
        env = self.environment()
        cmd = [str(self.game_dir / self.exe)]
        if scenario:
            cmd += ['--scenario', str(Path(scenario).resolve())]
        cmd += [str(a) for a in args]
        self.cmd = cmd
        self.lock = take_slot(self.locks, os.getpid(), say=self.say)
        try:
            self.err = open(self.log, 'wb')
            self.proc = subprocess.Popen(cmd, cwd=str(self.game_dir), env=env, stderr=self.err,
                                         stdout=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
                                         creationflags=BELOW_NORMAL if self.low else 0)
        except Exception:
            self.release()
            raise
        self.lock.write_text(str(self.proc.pid))   # the slot follows the game
        self.t0 = time.monotonic()
        return self

    # ------------------------------------------------------------------ live commands
    def command(self, line):
        with open(self.live, 'a') as f:
            f.write(line + '\n')

    def key(self, key, action='press', hold_ms=120):
        code = vk(key)
        if action == 'press':
            self.command('key=%ddown' % code)
            time.sleep(max(0, hold_ms) / 1000.0)
            self.command('key=%dup' % code)
        elif action in ('down', 'up'):
            self.command('key=%d%s' % (code, action))
        else:
            raise ValueError('action must be press, down or up')

    def click(self, x, y, hover=False):
        self.command('%s=%dx%d' % ('hover' if hover else 'click', int(x), int(y)))

    def mouse(self, dx, dy):
        self.command('mouse=%dx%d' % (int(dx), int(dy)))

    # ------------------------------------------------------------------ state
    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def text(self):
        try:
            return self.log.read_text(encoding='utf-8', errors='replace')
        except OSError:
            return ''

    def wait_line(self, pattern, timeout, step=0.5):
        """Wait until a log line matches; returns the match, or None on timeout or when the game exits."""
        rx = re.compile(pattern)
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            m = rx.search(self.text())
            if m:
                return m
            if not self.running():
                return rx.search(self.text())
            time.sleep(step)
        return None

    def newest_shot(self):
        files = sorted(glob.glob(str(self.run / 'shots' / '*.bmp')), key=os.path.getmtime)
        return files[-1] if files else None

    def quit(self, timeout=30):
        """Ask the game to close (the live 'close' command); kill this process only if it does not."""
        killed = False
        if self.running():
            self.command('close')
            try:
                self.proc.wait(timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
                killed = True
        if self.err:
            self.err.close()
            self.err = None
        self.release()
        return {'exit_code': self.proc.returncode if self.proc else None, 'killed': killed}

    def release(self):
        if self.lock:
            try:
                self.lock.unlink()
            except OSError:
                pass
            self.lock = None


if __name__ == '__main__':
    import argparse
    ap = argparse.ArgumentParser(description='Run the game hidden for N seconds and quit (a smoke check).')
    ap.add_argument('game_dir')
    ap.add_argument('run_dir')
    ap.add_argument('--locks')
    ap.add_argument('--seconds', type=float, default=60)
    ap.add_argument('--scenario')
    ap.add_argument('--env', action='append', default=[], help='K=V (RECOMP_* only)')
    ap.add_argument('args', nargs='*')
    a = ap.parse_args()
    g = Game(a.game_dir, a.run_dir, locks=a.locks, env=dict(e.split('=', 1) for e in a.env), say=print)
    g.launch(a.args, a.scenario)
    end = time.monotonic() + a.seconds
    while g.running() and time.monotonic() < end:
        time.sleep(1)
    print(g.quit())
    sys.exit(0)
