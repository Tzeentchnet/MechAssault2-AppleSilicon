"""Gate: hand-written C/C++ sources compile the same whatever the PC's code page.

    py -3.13 tools/utf8_guard.py [--root DIR] [--list]

MSVC reads a source file in the PC's ANSI code page unless it is told /utf-8. On Windows set to Japanese, Chinese or
Korean a UTF-8 character then reads as double-byte characters that can swallow the closing quote or the line end
(error C2001 "newline in constant": player report HEOXOW, 1.2.1). So each MSVC build here passes /utf-8:

  game    kit/source/game/CMakeLists.txt (add_compile_options, before any target; covers the runtime libraries)
  editor  editor/build.cmd (CFLAGS)

The check fails when a build's flag is gone and one of its hand-written sources (git-tracked .c .h .cpp .hpp .cc .inl,
outside folders that carry a third-party COPYING or LICENSE file) has a byte above 0x7F outside comments: in code, a
string or a character literal. Non-ASCII in comments is left alone, as the flag makes it harmless too.

Resource scripts (.rc) are read by rc.exe, which has no /utf-8: one with a byte above 0x7F outside comments needs
'#pragma code_page(65001)', flag or not.

--list prints every non-ASCII spot outside comments even when the flag is there. Exit 0 = pass, 1 = fail.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
BUILDS = [
    {'name': 'game', 'flag_file': 'kit/source/game/CMakeLists.txt',
     'flag': re.compile(r'^[ \t]*add_compile_options\([^)\n]*/utf-8', re.M), 'roots': ['kit/source/']},
    {'name': 'editor', 'flag_file': 'editor/build.cmd',
     'flag': re.compile(r'^set "CFLAGS=[^"\n]*/utf-8', re.M | re.I), 'roots': ['editor/']},
]
SOURCE = re.compile(r'\.(c|h|cpp|hpp|cc|inl)$', re.I)
RC = re.compile(r'\.rc$', re.I)
RC_UTF8 = re.compile(rb'^[ \t]*#[ \t]*pragma[ \t]+code_page\([ \t]*65001[ \t]*\)', re.M)
THIRD_PARTY = re.compile(r'(^|/)(COPYING|LICENSE)[^/]*$', re.I)
CMAKE_COMMENT = re.compile(r'#[^\n]*')


def tracked(root):
    """Repository-relative paths, forward slashes: git's list when it is a checkout, else every file."""
    try:
        out = subprocess.run(['git', '-C', str(root), 'ls-files', '-z'], capture_output=True, check=True,
                             creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0)).stdout
        return [p for p in out.decode('utf-8', 'replace').split('\0') if p]
    except (OSError, subprocess.CalledProcessError):
        return [p.relative_to(root).as_posix() for p in Path(root).rglob('*') if p.is_file()]


def code_spots(data):
    """(line, context) for every byte above 0x7F outside comments: context is code, string or char."""
    spots, state, i, line, n = [], 'code', 0, 1, len(data)
    while i < n:
        b = data[i]
        nxt = data[i + 1] if i + 1 < n else 0
        if b == 0x0A:
            line += 1
            if state == 'line':
                state = 'code'
        elif b > 0x7F:
            if state in ('code', 'string', 'char') and (not spots or spots[-1] != (line, state)):
                spots.append((line, state))
        elif state == 'code':
            if b == 0x2F and nxt == 0x2F:
                state, i = 'line', i + 1
            elif b == 0x2F and nxt == 0x2A:
                state, i = 'block', i + 1
            elif b == 0x22:
                state = 'string'
            elif b == 0x27:
                state = 'char'
        elif state == 'block':
            if b == 0x2A and nxt == 0x2F:
                state, i = 'code', i + 1
        elif state in ('string', 'char'):
            if b == 0x5C:                          # an escape: skip the next byte (unless it ends the line)
                if nxt != 0x0A:
                    i += 1
            elif b == (0x22 if state == 'string' else 0x27):
                state = 'code'
        i += 1
    return spots


def check(root=REPO, list_all=False):
    """(ok, report lines)."""
    root = Path(root)
    files = tracked(root)
    roots = [r for build in BUILDS for r in build['roots']]
    # third-party code: a folder inside a build root that carries its own COPYING or LICENSE file
    vendor = sorted({p.rsplit('/', 1)[0] + '/' for p in files if THIRD_PARTY.search(p) and '/' in p
                     and any(p.startswith(r) and len(p.rsplit('/', 1)[0]) + 1 > len(r) for r in roots)})
    own = [p for p in files if not any(p.startswith(v) for v in vendor)]
    ok, out = True, []
    for build in BUILDS:
        flag_path = root / build['flag_file']
        if not flag_path.is_file():
            out.append('%s: %s not found, skipped' % (build['name'], build['flag_file']))
            continue
        text = flag_path.read_text(encoding='utf-8', errors='replace')
        if flag_path.suffix.lower() == '.txt':
            text = CMAKE_COMMENT.sub('', text)          # a commented-out flag is no flag
        has_flag = bool(build['flag'].search(text))
        sources = [p for p in own if SOURCE.search(p) and any(p.startswith(r) for r in build['roots'])]
        hits = []
        for p in sources:
            spots = code_spots((root / p).read_bytes())
            hits += ['%s:%d (%s)' % (p, ln, ctx) for ln, ctx in spots]
        files_hit = len({h.split(':', 1)[0] for h in hits})
        if has_flag:
            out.append('%s: /utf-8 set in %s; %d sources, %d with non-ASCII outside comments (fine with the flag)'
                       % (build['name'], build['flag_file'], len(sources), files_hit))
            if list_all:
                out += ['  ' + h for h in hits]
        elif hits:
            ok = False
            out.append('FAIL %s: no /utf-8 in %s, and %d hand-written sources have non-ASCII outside comments. Add the '
                       'flag back, or write these with \\u / \\x escapes:' % (build['name'], build['flag_file'], files_hit))
            out += ['  ' + h for h in hits[:40]] + (['  ... %d more' % (len(hits) - 40)] if len(hits) > 40 else [])
        else:
            out.append('%s: no /utf-8 in %s, but its %d sources are ASCII outside comments'
                       % (build['name'], build['flag_file'], len(sources)))
    for p in own:
        if RC.search(p) and any(p.startswith(r) for r in roots):
            data = (root / p).read_bytes()
            spots = code_spots(data)
            if spots and not RC_UTF8.search(data):
                ok = False
                out.append('FAIL %s: non-ASCII outside comments without #pragma code_page(65001) (rc.exe has no '
                           '/utf-8): lines %s' % (p, ', '.join(str(ln) for ln, _ in spots[:10])))
    if vendor:
        out.append('third-party folders not checked: %s' % ', '.join(v.rstrip('/') for v in vendor))
    return ok, out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--root', default=str(REPO), help='repository root (default: this checkout)')
    ap.add_argument('--list', action='store_true', help='list non-ASCII spots even when the flag is set')
    a = ap.parse_args(argv)
    ok, out = check(a.root, a.list)
    print('\n'.join(out))
    print('utf8 guard: %s' % ('pass' if ok else 'FAIL'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
