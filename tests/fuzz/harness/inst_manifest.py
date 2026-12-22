"""The installer's readers of the records an earlier run left in an install (kit/installer: install.py, precheck.py,
selfupdate.py): recomp-install.json (the stamp), _work/state.json (an unfinished run), recomp-manifest.json, _work/cache.json,
_previous/previous.json and %LOCALAPPDATA%\\MechAssault2\\installer.json. The fuzz bytes go into every one of them (a
damaged disk, a half-written file after a power loss, a hand edit) in a temporary install folder; nothing outside it is read
or written (the records are served from memory through precheck.read_json, which does the same decode and parse).
Install.Stop is the installer's own clean message; any other exception reaches the player as a traceback."""
import json
import os
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'kit' / 'installer'))
import precheck  # noqa: E402
import install  # noqa: E402
import selfupdate  # noqa: E402

ROOT = Path(tempfile.gettempdir()) / ('fuzz_inst_manifest_%d' % os.getpid())
DEST = ROOT / 'MechAssault 2 Expanded'
LOCAL = ROOT / 'local'
for p in ('MechAssault 2.exe', 'game_files/ma2.xbe', 'pc_assets/common.mgf', 'README.txt'):
    (DEST / p).parent.mkdir(parents=True, exist_ok=True)
    (DEST / p).write_bytes(b'x')
for d in (DEST / '_work', DEST / install.PREVIOUS, LOCAL):
    d.mkdir(parents=True, exist_ok=True)
precheck.local_dir = lambda: LOCAL          # never the player's %LOCALAPPDATA%
TARGETS = [DEST / precheck.STAMP, DEST / '_work' / 'state.json', DEST / install.MANIFEST, DEST / '_work' / install.CACHE_FILE,
           DEST / install.PREVIOUS / install.PREVIOUS_JSON, LOCAL / 'installer.json']
SEEDS = [b'{"kit_id": "abc", "version": "1.2.3", "shortcuts": ["x.lnk"], "options": {"textures": ["2x"], "videos": true}}',
         b'{"done": ["check", "disc"], "events": ["a"], "lowmem": {"units": {"recomp_0001.c": ["/cgthreads1", "/O1"]}}}',
         b'{"schema": 1, "kit_id": "abc", "files": {"README.txt": [1, "00"]}}',
         b'{"schema": 1, "root": "C:\\\\MA2RecompBuild-1", "files": ["a"]}',
         b'{"low_memory_build": {"one_codegen_thread": 3, "lighter_optimisation": {"a.c": "/O1"}}}']
DICT = ['"kit_id"', '"version"', '"public_version"', '"shortcuts"', '"options"', '"textures"', '"videos"', '"done"', '"files"',
        '"schema"', '"root"', '"build_root"', '"events"', '"lowmem"', '"units"', '"low_memory_build"', '"dest"', '"xiso"',
        '"managed_by"', '"core_done"', 'null', 'true', '[]', '{}', '1e999', '-1']


_CUR = [b'']
_read_json = precheck.read_json


def _fast_read_json(path):
    """precheck.read_json on the fuzz bytes for the record files (the same decode and parse; no disk round trip per run)."""
    if Path(path) in TARGETS:
        try:
            return json.loads(_CUR[0].decode('utf-8'))
        except ValueError:
            return None
    return _read_json(path)


precheck.read_json = _fast_read_json


ODD = [5, -1, 1e308, 'x', '', [], [1, None], {}, {'a': 1}, None, True]


def variants(obj):
    """A record that parses: the same record with each field (and each field of a nested object) of another JSON type."""
    if not isinstance(obj, dict) or len(obj) > 40:
        return
    for k, v in obj.items():
        for odd in ODD:
            yield dict(obj, **{k: odd})
        if isinstance(v, dict) and len(v) <= 20:
            for k2 in v:
                for odd in ODD:
                    yield dict(obj, **{k: dict(v, **{k2: odd})})
        if isinstance(v, list) and v:
            for odd in ODD:
                yield dict(obj, **{k: [odd] + v[1:]})


def check(data):
    _CUR[0] = data
    readers(data)
    try:
        obj = json.loads(data.decode('utf-8'))
    except ValueError:
        return
    for i, var in enumerate(variants(obj)):
        if i >= 400:
            break
        _CUR[0] = json.dumps(var).encode()
        readers(_CUR[0])


def readers(data):
    stamp = precheck.read_stamp(DEST)
    precheck.read_state(DEST)
    precheck.remembered_install()
    precheck.check_folder(str(DEST))
    install.install_relation(DEST)
    install.read_manifest(DEST)
    try:
        install.verify_manifest(DEST)
    except Exception:   # noqa: BLE001 -- its one caller (Install.check_manifest) logs any error and goes on
        pass
    install.kept_build_folder(DEST)
    install.read_cache(DEST / '_work')
    install.read_previous(DEST)
    install.launcher_missing_extras(DEST, ['2x', '4x'], True)
    install.launcher_plan(DEST)
    selfupdate.shortcut_kinds(stamp, lambda where: ROOT)
    try:
        install.uninstall_plan(DEST)
    except install.Stop:
        pass
