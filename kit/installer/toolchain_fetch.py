"""The C++ toolchain for Linux (Wine / Proton): fetched the way FFmpeg is, every archive checked before use.

Microsoft's C++ Build Tools do not install under Wine, so there the game is compiled with the Windows builds of LLVM
(clang-cl, lld-link, llvm-rc, llvm-mt), the Microsoft C runtime and Windows SDK (laid out by xwin from Microsoft's own
package feed), CMake and Ninja. data/toolchain.json pins each part: its version, archive, URLs and SHA-256. An archive is
checked against its SHA-256 before a single file is taken out of it, and only the paths the spec names ("take") are ever
written, so a crafted archive cannot place files anywhere else. A part whose sha256 is still null is never downloaded.

The target folder (wine_host.toolchain_dir(), %LOCALAPPDATA%\\MechAssault2\\Toolchain inside the Wine prefix) gets
llvm\\, cmake\\, ninja\\ and xwin\\ (the CRT and SDK). xwin itself runs once, only when ensure(..., accept_licence=True) is
called: that is the player's yes to Microsoft's licence terms (the launcher's tick, or the installer's button).

Where the parts come from, in order:
  1. the target folder, when the part is already complete
  2. MA2_TOOLCHAIN_SOURCE: a folder holding the pinned archives (the same file names), or the parts already laid out
     (llvm\\, cmake\\, ninja\\, xwin\\); nothing is downloaded then (tests, players without internet)
  3. a copy the player put in place by hand (1.2.2, MA2-7JSHIA): the pinned archive under its published name in the target
     folder, in the part's own folder there, or in the Downloads folder; for Ninja also ninja.exe itself ("loose" in the
     spec). Used only when its SHA-256 is the recorded one; any other file of that name is left alone (and logged).
  4. the published URLs (download.py: resume, retries, the per-user download cache). A download whose SHA-256 differs is
     deleted and downloaded once more.

Each archive is opened with the reader for the format its pinned name says (.zip: zipfile; .tar.xz / .tar.gz: tarfile), never
by the name of the file on disk. 1.2.1 went by the file name, and a download is saved as <archive>.download, so every .zip
(CMake, Ninja) went to tarfile and failed with "ReadError: invalid header" after its SHA-256 had matched (MA2-7JSHIA,
MA2-PTWN24: every Proton install that downloaded the toolchain stopped there).
"""
import hashlib, json, os, shutil, subprocess, tarfile, zipfile
from pathlib import Path, PurePosixPath
import download as dl
import wine_host

SPEC = json.loads((Path(__file__).resolve().parent / 'data' / 'toolchain.json').read_text(encoding='utf-8'))
PARTS = ('llvm', 'cmake', 'ninja')                 # archives; the 'xwin' part makes the CRT/SDK folder
MAX_BYTES = 2 << 30
MAGIC = {'.zip': b'PK\x03\x04', '.xz': b'\xfd7zXZ\x00', '.gz': b'\x1f\x8b'}


def download_bytes(spec=None):
    """What the player gets for the Linux toolchain, in bytes, from data/toolchain.json: the four pinned archives' recorded sizes
    (llvm, cmake, ninja, xwin) plus the measured size of the CRT/SDK that xwin lays out (xwin.splat_bytes). 1,680,568,089 for
    the 11-24 pins."""
    spec = spec or SPEC
    return sum(int(spec[n]['bytes']) for n in PARTS + ('xwin',)) + int(spec['xwin']['splat_bytes'])


def size_text(spec=None):
    """'1.7 GB' (decimal GB, one decimal): the size every player-facing text names, so it cannot drift from the pins."""
    return '%.1f GB' % (download_bytes(spec) / 1e9)


class FetchError(Exception):
    """The toolchain could not be had; the message says what to do."""


class Cancelled(Exception):
    pass


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''): h.update(block)
    return h.hexdigest()


def _wanted(spec, name):
    """The path under the part's folder for archive member `name`, or None when the spec does not take it (or it escapes)."""
    n = name.replace('\\', '/').lstrip('./')
    root = spec.get('root') or ''
    if root:
        if not n.startswith(root + '/'): return None
        n = n[len(root) + 1:]
    p = PurePosixPath(n)
    if not n or p.is_absolute() or '..' in p.parts or ':' in n: return None
    for t in spec['take']:
        if (t.endswith('/') and n.startswith(t)) or n == t: return n
    return None


class BadFile(FetchError):
    """The file at hand is not the published archive (its SHA-256 differs): a damaged or changed download, fetched once more."""


def archive_format(spec):
    """'zip' or 'tar': the format of the published archive, from its pinned name in data/toolchain.json. Never from the name of
    the file on disk: a download is saved as <archive>.download, a cached copy under its cache name."""
    return 'zip' if spec['archive'].lower().endswith('.zip') else 'tar'


def unpack(archive, spec, target, cancelled=lambda: False):
    """In this order: the part must be pinned; `archive` must have the pinned SHA-256 (else BadFile, and nothing is opened); only
    then is it opened, with the reader for the published format (archive_format), and the members the spec takes are written
    into `target` (replaced as a whole, only after every member was read)."""
    archive, target = Path(archive), Path(target)
    if not spec.get('sha256'):
        raise FetchError('%s %s is not pinned in this installer yet' % (spec['archive'], spec['version']))
    if sha256(archive) != spec['sha256']:
        raise BadFile('%s is not the published %s (its SHA-256 differs)' % (archive.name, spec['archive']))
    tmp = target.with_name(target.name + '.new')
    if tmp.exists(): shutil.rmtree(tmp)
    got = 0
    try:
        if archive_format(spec) == 'zip':
            with zipfile.ZipFile(archive) as z:
                for info in z.infolist():
                    if cancelled(): raise Cancelled()
                    rel = _wanted(spec, info.filename)
                    if rel is None or info.is_dir(): continue
                    out = tmp / rel; out.parent.mkdir(parents=True, exist_ok=True)
                    with z.open(info) as src, open(out, 'wb') as dst: shutil.copyfileobj(src, dst, 1 << 20)
                    got += 1
        else:
            with tarfile.open(archive, 'r|*') as t:          # one pass through the stream: a 1 GB .tar.xz is read once
                for m in t:
                    if cancelled(): raise Cancelled()
                    rel = _wanted(spec, m.name)
                    if rel is None or not m.isfile(): continue
                    out = tmp / rel; out.parent.mkdir(parents=True, exist_ok=True)
                    src = t.extractfile(m)
                    with open(out, 'wb') as dst: shutil.copyfileobj(src, dst, 1 << 20)
                    got += 1
    except (Cancelled, FetchError):
        shutil.rmtree(tmp, ignore_errors=True); raise
    except Exception as e:
        shutil.rmtree(tmp, ignore_errors=True)
        raise FetchError('%s could not be read (%s: %s)' % (archive.name, type(e).__name__, e))
    missing = [t for t in spec['take'] if not t.endswith('/') and not (tmp / t).is_file() and not t.endswith('.TXT')]
    if missing or not got:
        shutil.rmtree(tmp, ignore_errors=True)
        raise FetchError('%s does not hold %s' % (archive.name, ', '.join(missing) or 'the expected files'))
    if target.exists(): shutil.rmtree(target)
    os.replace(tmp, target)


def _part_ok(root, name):
    miss = wine_host.toolchain_missing(root)
    return {'llvm': 'llvm', 'cmake': 'cmake', 'ninja': 'ninja', 'xwin': 'sdk'}[name] not in miss


def _from_source(src, name, spec, target, cancelled):
    """MA2_TOOLCHAIN_SOURCE: the pinned archive, or the part already laid out. True when the part was taken from there."""
    src = Path(wine_host.dos_path(src))
    laid = src / ('xwin' if name == 'xwin' else spec['dest'])
    if laid.is_dir():
        if (target / laid.name).exists(): shutil.rmtree(target / laid.name)
        shutil.copytree(laid, target / laid.name, symlinks=False)
        return True
    a = src / spec['archive']
    if a.is_file():
        unpack(a, spec, target / spec['dest'], cancelled); return True
    return False


def _clear(folder, log):
    """Delete a folder an earlier run left (never one the player made: only the toolchain's own output). A folder that will not go
    is moved aside; FetchError when neither works."""
    folder = Path(folder)
    if not os.path.lexists(folder): return
    shutil.rmtree(folder, ignore_errors=True)
    if not os.path.lexists(folder): return
    for n in range(1, 100):
        aside = folder.with_name('%s.old%d' % (folder.name, n))
        if os.path.lexists(aside): shutil.rmtree(aside, ignore_errors=True)
        if os.path.lexists(aside): continue
        try:
            os.replace(folder, aside)
        except OSError:
            break
        shutil.rmtree(aside, ignore_errors=True)
        log('    %s from an earlier try was moved aside to %s' % (folder.name, aside.name))
        return
    raise FetchError('%s is left from an earlier try and could not be deleted. Close any program using it, delete the folder, and '
                     'press Try again.' % folder)


def run_xwin(target, log, cancelled):
    """xwin.exe (unpacked under target\\xwin-tool) lays out the Microsoft CRT and Windows SDK in target\\xwin."""
    spec = SPEC['xwin']
    exe = Path(target) / spec['dest'] / 'xwin.exe'
    out, cache = Path(target) / 'xwin', Path(target) / 'xwin-cache'
    # MA2-6AMCFN: what a stopped or failed earlier run left in target\xwin makes splat stop on its SDK-version link (os error 183) on
    # every retry. The folder is only ever xwin's own output (wine_host checks it after this run), so it is laid out fresh each time;
    # so is xwin's unpack scratch. Its downloads (cache\dl, each checked against Microsoft's manifest) are kept for the retry.
    _clear(out, log)
    _clear(cache / 'unpack', log)
    args = [str(exe), '--cache-dir', str(cache)] + list(spec['args']) + ['--output', str(out)]
    log('    xwin %s: the Microsoft C runtime and Windows SDK from Microsoft\'s package feed' % spec['version'])
    p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                         creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    tail = []
    for raw in p.stdout:
        if cancelled():
            p.kill(); raise Cancelled()
        line = raw.decode('utf-8', 'replace').rstrip()
        if line: tail = (tail + [line])[-10:]
    if p.wait() != 0:
        raise FetchError('xwin stopped (exit %s): %s' % (p.returncode, ' | '.join(tail[-3:])))
    shutil.rmtree(cache, ignore_errors=True)
    shutil.rmtree(Path(target) / spec['dest'], ignore_errors=True)


def ensure(target, log=print, cancelled=lambda: False, accept_licence=True):
    """Make `target` hold the complete toolchain (wine_host.toolchain_missing() empty). Raises FetchError or Cancelled."""
    target = Path(target); target.mkdir(parents=True, exist_ok=True)
    if not wine_host.toolchain_missing(target): return target
    log('  The C++ toolchain for Linux (LLVM clang %s, CMake, Ninja, the Microsoft C runtime and Windows SDK) is downloaded once and '
        'kept in %s; every archive is checked against its recorded SHA-256' % (SPEC['llvm']['version'], target))
    source = os.environ.get('MA2_TOOLCHAIN_SOURCE', '').strip().strip('"')
    for name in PARTS + ('xwin',):
        if _part_ok(target, name): continue
        if cancelled(): raise Cancelled()
        spec = SPEC[name]
        if source:
            if _from_source(source, name, spec, target, cancelled):
                log('    %s %s: from %s' % (name, spec['version'], source))
                if name != 'xwin' or _part_ok(target, name): continue
            elif name != 'xwin':
                raise FetchError('%s is not in %s (MA2_TOOLCHAIN_SOURCE)' % (spec['archive'], source))
        if name == 'xwin':
            if not accept_licence:
                raise FetchError('The Microsoft C runtime and Windows SDK need your yes to Microsoft\'s licence terms first.')
            xspec = dict(spec)
            if not (target / spec['dest'] / 'xwin.exe').is_file() and not _placed(xspec, target, log, cancelled):
                _download(xspec, target, log, cancelled)
            run_xwin(target, log, cancelled)
            if not _part_ok(target, 'xwin'): raise FetchError('xwin finished, but the Windows SDK it laid out is incomplete')
            continue
        if _placed(spec, target, log, cancelled) and _part_ok(target, name): continue
        _download(spec, target, log, cancelled)
    miss = wine_host.toolchain_missing(target)
    if miss: raise FetchError('the toolchain is still incomplete: %s' % ', '.join(miss))
    log('    toolchain ready: %s' % target)
    return target


def _drop_dirs(target, spec):
    """Where a player may have put a part's archive (or Ninja's ninja.exe) by hand: the Toolchain folder, the part's own folder
    in it, and this (Wine) user's Downloads folder (under plain Wine usually the Linux Downloads folder)."""
    dirs = [Path(target), Path(target) / spec['dest']]
    home = os.environ.get('USERPROFILE', '').strip()
    if home: dirs.append(Path(home) / 'Downloads')
    return dirs


def _placed(spec, target, log, cancelled):
    """A copy of the part the player put in place by hand (_drop_dirs): the pinned archive under its published name, or for a
    one-file part each file in spec['loose'] (name: SHA-256 of that file itself). Used only when the SHA-256 is the recorded
    one; another file of that name is logged and left alone. The player's file is never moved or deleted. True when the part
    was laid out from one."""
    if not spec.get('sha256'): return False
    target = Path(target); dest = target / spec['dest']
    seen = set()
    for d in _drop_dirs(target, spec):
        a = d / spec['archive']
        try:
            if not a.is_file(): continue
            key = os.path.normcase(str(a.resolve()))
            if key in seen: continue
            seen.add(key)
            if sha256(a) != spec['sha256']:
                log('    %s in %s is not the published file (its SHA-256 differs); not used' % (a.name, d)); continue
            src = a
            if d == dest:                              # unpack replaces this folder as a whole: read a copy from beside it
                src = target / (spec['archive'] + '.placed'); shutil.copyfile(a, src)
            try:
                unpack(src, spec, dest, cancelled)
            finally:
                if src != a: src.unlink(missing_ok=True)
            log('    %s %s: the copy in %s (SHA-256 checked)' % (spec['archive'], spec['version'], d))
            return True
        except Cancelled:
            raise
        except (OSError, FetchError) as e:
            log('    %s in %s not used (%s)' % (spec['archive'], d, e))
    loose = spec.get('loose') or {}
    files = [t for t in spec['take'] if not t.endswith('/')]
    if not loose or len(files) != len(spec['take']) or set(files) - set(loose): return False
    for d in _drop_dirs(target, spec):
        if d == dest: continue                         # files already there count as the part (wine_host.toolchain_missing)
        try:
            if not all((d / n).is_file() for n in files): continue
            if any(sha256(d / n) != loose[n] for n in files):
                log('    %s in %s is not the published file (its SHA-256 differs); not used' % (', '.join(files), d)); continue
            tmp = dest.with_name(dest.name + '.new')
            if tmp.exists(): shutil.rmtree(tmp)
            for n in files:
                (tmp / n).parent.mkdir(parents=True, exist_ok=True); shutil.copyfile(d / n, tmp / n)
            if any(sha256(tmp / n) != loose[n] for n in files):       # changed while it was copied
                shutil.rmtree(tmp, ignore_errors=True); continue
            if dest.exists(): shutil.rmtree(dest)
            os.replace(tmp, dest)
            log('    %s %s: %s in %s (SHA-256 checked)' % (spec['dest'], spec['version'], ', '.join(files), d))
            return True
        except OSError as e:
            log('    %s in %s not used (%s)' % (', '.join(files), d, e))
    return False


def failed_text(spec, target, why):
    """The stop text when a part could not be had: the cause, then what to do (try again, or put the file in place by hand)."""
    return ('Could not get %s: %s. Check the internet connection and press Resume. If it keeps failing, download %s yourself and put '
            'it, unchanged, in %s, then press Resume (it is used when its SHA-256 matches).'
            % (spec['archive'], why, spec['urls'][0], target))


def _download(spec, target, log, cancelled):
    """Download the part's archive and unpack it (unpack checks its SHA-256 first). A file that is not the published one (BadFile:
    a damaged or changed download) is deleted and downloaded once more; anything else goes on to the next URL."""
    if not spec.get('sha256'):
        raise FetchError('%s %s is not pinned in this installer yet, so it is not downloaded. Put %s in the folder named by '
                         'MA2_TOOLCHAIN_SOURCE.' % (spec['archive'], spec['version'], spec['archive']))
    ext = Path(spec['archive']).suffix.lower()
    out = Path(target) / (spec['archive'] + '.download')
    for old in (out, out.with_name(out.name + '.part')):          # what a stopped earlier run left: never read again
        try: old.unlink()
        except OSError: pass
    last = None
    for url in spec['urls']:
        for again in (False, True):
            if again: log('    downloading it once more (that copy was damaged and is deleted)')
            log('    downloading %s' % url)
            try:
                dl.fetch_and_use(url, out, lambda a: unpack(a, spec, Path(target) / spec['dest'], cancelled),
                                 log, cancelled, cache_key='toolchain-%s-%s' % (spec['sha256'][:16], spec['archive']),
                                 max_bytes=MAX_BYTES, magic=MAGIC.get(ext))
                return
            except dl.Cancelled:
                raise Cancelled()
            except Cancelled:
                raise
            except BadFile as e:                       # fetch_and_use has deleted the .download already
                last = e; log('    not used (%s)' % e)
                if again: break
            except Exception as e:
                last = e; log('    not used (%s)' % e)
                break
    raise FetchError(failed_text(spec, target, last))
