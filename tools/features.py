"""Feature-lane merge check: with every 2.0 feature switch off, the merged build plays like the shipped release.

    py -3.13 tools/gate.py features --static                     # registry check only (no game; also a quick gate)
    py -3.13 tools/gate.py features --shipped DIR --merged DIR --bot-map FILE [--locks DIR] [--runs 3] [--out DIR]
                                    [--scenarios bots2,menus] [--on LANE]

The lanes and their switches are listed in tools/features.json. Two checks:

  static   every switch a lane lists is in tools/switches.json (a lane that is not merged yet is reported, not failed)
           and its recorded default is off (0, unset or empty); "unknown" is a warning. A lane switch whose default
           is anything else fails: new behaviour is default OFF.
  game     tools/compare.py with A = the shipped install (no switches) and B = the merged build's install with no
           switches either (tools/game_run.py drops every RECOMP_* of the calling environment, so "off" means unset).
           Default scenarios: bots2 (Team Destruction 2 against 2, the bot recorder's statistics against the band)
           and menus. B must not FAIL. --on LANE adds that lane's "on" switches to B instead: informational, a lane's
           own A/B, not the merge check.

Build once, then run: the merged install is a dev install of the merged branch (docs/building.md section 2,
`kit/installer/install.py --update` on a --keep-work install). Exit code 0 when nothing failed.
"""
import argparse, json, os, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
OFF = {'0', 'unset', '', 'off', '0.0'}


def load(path=None):
    p = Path(path) if path else HERE / 'features.json'
    d = json.loads(p.read_text(encoding='utf-8'))
    for lane in d.get('lanes', []):
        for k in ('name', 'switches'):
            if k not in lane:
                raise SystemExit('%s: lane without %r: %r' % (p.name, k, lane))
        for s in list(lane['switches']) + list(lane.get('on_env', {})):
            if not s.startswith('RECOMP_'):
                raise SystemExit('%s: lane %s: %s is not a RECOMP_* switch' % (p.name, lane['name'], s))
    return d


def static_check(features, registry):
    """(ok, lines). registry: the parsed tools/switches.json."""
    known = {s['name']: s for s in registry.get('switches', [])}
    ok, lines = True, []
    for lane in features.get('lanes', []):
        for name in lane['switches']:
            s = known.get(name)
            if s is None:
                lines.append('%-10s %-32s not in the registry (lane not merged yet)' % (lane['name'], name))
            elif s['default'] in OFF:
                lines.append('%-10s %-32s off by default (%s)' % (lane['name'], name, s['default'] or 'empty'))
            elif s['default'] == 'unknown':
                lines.append('%-10s %-32s WARNING default unknown to the registry: check it by hand' % (lane['name'], name))
            else:
                ok = False
                lines.append('%-10s %-32s FAIL default %s (new behaviour must be off by default)' % (lane['name'], name, s['default']))
    return ok, lines


def compare_argv(a, features):
    argv = ['--a', a.shipped, '--a-label', 'shipped', '--b', a.merged, '--scenarios', a.scenarios,
            '--runs', str(a.runs), '--bot-map', a.bot_map]
    if a.on:
        lane = next((l for l in features.get('lanes', []) if l['name'] == a.on), None)
        if lane is None:
            raise SystemExit('no lane %r in tools/features.json' % a.on)
        argv += ['--b-label', '%s-on' % a.on]
        for k, v in lane.get('on_env', {}).items():
            argv += ['--b-env', '%s=%s' % (k, v)]
    else:
        argv += ['--b-label', 'features-off']
    for opt in ('locks', 'out', 'seconds'):
        v = getattr(a, opt)
        if v is not None:
            argv += ['--' + opt, str(v)]
    if a.low:
        argv.append('--low')
    return argv


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--static', action='store_true', help='only the registry check (no game)')
    ap.add_argument('--features', help='lane list (default tools/features.json)')
    ap.add_argument('--registry', help='switch registry (default tools/switches.json)')
    ap.add_argument('--shipped', help='installed game folder of the shipped release (A)')
    ap.add_argument('--merged', help='installed game folder built from the merged branch (B)')
    ap.add_argument('--bot-map', help='.ma2map for the bot match scenarios')
    ap.add_argument('--scenarios', default='bots2,menus')
    ap.add_argument('--runs', type=int, default=3)
    ap.add_argument('--seconds', type=int)
    ap.add_argument('--on', metavar='LANE', help="B runs with this lane's on switches (informational)")
    ap.add_argument('--locks')
    ap.add_argument('--out')
    ap.add_argument('--low', action='store_true')
    a = ap.parse_args(argv)
    features = load(a.features)
    registry = json.loads(Path(a.registry or HERE / 'switches.json').read_text(encoding='utf-8'))
    ok, lines = static_check(features, registry)
    print('features static: %s' % ('ok' if ok else 'FAIL'))
    for l in lines:
        print('  ' + l)
    if a.static or not ok:
        return 0 if ok else 1
    if not (a.shipped and a.merged and a.bot_map):
        raise SystemExit('the game check needs --shipped, --merged and --bot-map (or --static)')
    sys.path.insert(0, str(HERE))
    import compare
    return compare.main(compare_argv(a, features))


if __name__ == '__main__':
    sys.exit(main())
