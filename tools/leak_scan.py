"""Scan public C/C++ sources against a private reference tree for shared token runs.

    py -3.13 tools/leak_scan.py --private <dir> [--public <dir>] [--threshold N] [--exclusions <json>]

Normalises C/C++ source files by stripping comments, collapsing whitespace, and replacing string,
char, and numeric literals with placeholders while keeping identifiers, operators, and 1-based line
numbers. Reports maximal shared token runs of length >= threshold (default 40). Exit code 0 on 0
non-excluded hits, 1 on any hit.
"""
import argparse
import fnmatch
import json
import os
import re
import sys
from collections import defaultdict
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DEFAULT_EXCLUSIONS = REPO / 'tools' / 'leak_scan_exclusions.json'

PUBLIC_EXTS = {'.c', '.h', '.cpp', '.hpp', '.inc'}
PRIVATE_EXTS = {'.c', '.h'}
SKIP_DIRS = {'.git', 'build', 'out', 'dist', '__pycache__', '.venv', 'venv', 'node_modules', 'CMakeFiles'}
# Pure normalised literal initializer lists (e.g. "{ <NUM>, <NUM>, ... }") lose their values under
# literal normalisation and would otherwise match unrelated lookup tables across files.
LITERAL_LIST_TOKENS = {'<NUM>', '<STR>', '<CHR>', ',', '{', '}', ';', '-', '+'}

# Single-pass C/C++ lexer preserving 1-based line numbers.
TOKEN_RX = re.compile(
    r'(?P<BLOCK_COMMENT>/\*[\s\S]*?\*/)'
    r'|(?P<LINE_COMMENT>//[^\n]*)'
    r'|(?P<STRING>(?:u8|u|U|L)?"(?:\\(?:\r?\n|.)|[^"\\\n])*")'
    r'|(?P<CHAR>(?:u8|u|U|L)?\'(?:\\(?:\r?\n|.)|[^\'\\\n])*\')'
    r'|(?P<NUM>(?:0[xX][0-9a-fA-F\']+(?:\.[0-9a-fA-F\']*)?(?:[pP][+-]?[0-9\']+)?'
    r'|0[bB][01\']+'
    r'|\d[\d\']*\.(?:[\d\']*)?(?:[eE][+-]?[\d\']+)?'
    r'|\.\d[\d\']*(?:[eE][+-]?[\d\']+)?'
    r'|\d[\d\']*(?:[eE][+-]?[\d\']+)?)[uUlLfFdD]*)'
    r'|(?P<IDENT>[A-Za-z_][A-Za-z0-9_]*)'
    r'|(?P<OP><<=|>>=|\.\.\.|->\*|->|::|<<|>>|<=|>=|==|!=|&&|\|\||\+\+|--'
    r'|\+=|-=|\*=|/=|%=|&=|\|=|\^=|##|\.\*|[{}()\[\];,.:?~+\-*/%&|^!=<>#@\\])'
    r'|(?P<NEWLINE>\n)'
    r'|(?P<WS>[ \t\r\f\v]+)'
    r'|(?P<OTHER>.)'
)

HASH_MOD = (1 << 61) - 1
HASH_BASE = 1000003


def tokenize(text):
    """Return (tokens, lines) for C/C++ source text with 1-based line numbers."""
    tokens = []
    lines = []
    line = 1
    for m in TOKEN_RX.finditer(text):
        kind = m.lastgroup
        val = m.group()
        if kind == 'NEWLINE':
            line += 1
        elif kind == 'WS' or kind == 'LINE_COMMENT':
            continue
        elif kind == 'BLOCK_COMMENT':
            line += val.count('\n')
        elif kind == 'STRING':
            tokens.append('<STR>')
            lines.append(line)
            line += val.count('\n')
        elif kind == 'CHAR':
            tokens.append('<CHR>')
            lines.append(line)
            line += val.count('\n')
        elif kind == 'NUM':
            tokens.append('<NUM>')
            lines.append(line)
        elif kind in ('IDENT', 'OP'):
            tokens.append(val)
            lines.append(line)
        else:
            if val == '\n':
                line += 1
    return tokens, lines


def iter_source_files(root, exts, skip_build=False):
    """Yield sorted (rel_posix_path, abs_path) for matching files under root."""
    root = Path(root).resolve()
    found = []
    for dirpath, dirnames, filenames in os.walk(root):
        if skip_build:
            dirnames[:] = sorted(
                d for d in dirnames
                if d not in SKIP_DIRS and not d.startswith(('build-', 'out-'))
            )
        else:
            dirnames[:] = sorted(d for d in dirnames if d != '.git')
        for fname in sorted(filenames):
            p = Path(dirpath) / fname
            if p.suffix.lower() in exts:
                found.append((p.relative_to(root).as_posix(), p))
    found.sort(key=lambda item: item[0])
    return found


def load_exclusions(path):
    """Load exclusion rules from JSON; returns a list of normalised rule dicts."""
    if path is None:
        return []
    raw = json.loads(Path(path).read_text(encoding='utf-8'))
    entries = raw.get('exclusions', []) if isinstance(raw, dict) else raw
    if not isinstance(entries, list):
        raise ValueError('exclusions JSON must be a list or an object with an "exclusions" list')
    rules = []
    for idx, entry in enumerate(entries):
        if not isinstance(entry, dict):
            raise ValueError(f'exclusion entry #{idx} must be an object')
        if not entry.get('reason'):
            raise ValueError(f'exclusion entry #{idx} is missing a "reason" field')
        rule = {
            'public': entry.get('public'),
            'private': entry.get('private'),
            'tokens': None,
            'reason': entry['reason'],
        }
        toks = entry.get('tokens')
        if toks is not None:
            if isinstance(toks, str):
                rule['tokens'], _ = tokenize(toks)
            elif isinstance(toks, list) and all(isinstance(t, str) for t in toks):
                rule['tokens'] = toks
            else:
                raise ValueError(f'exclusion entry #{idx} "tokens" must be a string or list of strings')
        if not any((rule['public'], rule['private'], rule['tokens'])):
            raise ValueError(f'exclusion entry #{idx} must specify at least one of public, private, or tokens')
        rules.append(rule)
    return rules


def is_subsequence(needle, haystack):
    """Return True if needle appears as a contiguous slice of haystack."""
    n = len(needle)
    m = len(haystack)
    if n == 0 or n > m:
        return False
    first = needle[0]
    limit = m - n + 1
    for i in range(limit):
        if haystack[i] == first and haystack[i:i + n] == needle:
            return True
    return False


def is_excluded(pub_rel, priv_rel, hit_tokens, rules):
    """Return True if a hit matches any exclusion rule."""
    for rule in rules:
        if rule['public'] and not fnmatch.fnmatch(pub_rel, rule['public']):
            continue
        if rule['private'] and not fnmatch.fnmatch(priv_rel, rule['private']):
            continue
        if rule['tokens'] is not None and not is_subsequence(hit_tokens, rule['tokens']):
            continue
        return True
    return False


def rolling_hashes(ids, is_code, k, min_code):
    """Yield (pos, hash_val) for every k-gram in ids with at least min_code non-literal-list tokens."""
    n = len(ids)
    if n < k:
        return
    base_pow = pow(HASH_BASE, k - 1, HASH_MOD)
    h = 0
    code_cnt = 0
    for i in range(k):
        h = (h * HASH_BASE + ids[i]) % HASH_MOD
        code_cnt += is_code[i]
    if code_cnt >= min_code:
        yield 0, h
    for i in range(1, n - k + 1):
        h = ((h - ids[i - 1] * base_pow) * HASH_BASE + ids[i + k - 1]) % HASH_MOD
        code_cnt += is_code[i + k - 1] - is_code[i - 1]
        if code_cnt >= min_code:
            yield i, h


def scan(public_dir, private_dir, threshold=40, exclusions=None):
    """Return sorted list of maximal shared token hits of length >= threshold."""
    if threshold < 1:
        raise ValueError('threshold must be >= 1')
    rules = exclusions or []
    min_code = min(6, max(1, threshold // 4))

    token_to_id = {}

    def intern_tokens(toks):
        ids = []
        is_code = []
        for t in toks:
            tid = token_to_id.get(t)
            if tid is None:
                tid = len(token_to_id) + 1
                token_to_id[t] = tid
            ids.append(tid)
            is_code.append(0 if t in LITERAL_LIST_TOKENS else 1)
        return ids, is_code

    # Index all non-trivial k-grams in private files.
    priv_files = []
    index = defaultdict(list)
    for rel, path in iter_source_files(private_dir, PRIVATE_EXTS, skip_build=False):
        text = path.read_text(encoding='utf-8', errors='replace')
        toks, lines = tokenize(text)
        if len(toks) < threshold:
            continue
        ids, is_code = intern_tokens(toks)
        p_idx = len(priv_files)
        priv_files.append((rel, toks, ids, lines))
        for pos, h in rolling_hashes(ids, is_code, threshold, min_code):
            index[h].append((p_idx, pos))

    if not priv_files:
        return []

    hits = []
    for pub_rel, path in iter_source_files(public_dir, PUBLIC_EXTS, skip_build=True):
        text = path.read_text(encoding='utf-8', errors='replace')
        pub_toks, pub_lines = tokenize(text)
        pub_len = len(pub_toks)
        if pub_len < threshold:
            continue
        pub_ids, pub_is_code = intern_tokens(pub_toks)

        for i, h in rolling_hashes(pub_ids, pub_is_code, threshold, min_code):
            candidates = index.get(h)
            if not candidates:
                continue
            for p_idx, j in candidates:
                priv_rel, _, priv_ids, priv_lines = priv_files[p_idx]
                # Only extend from the left boundary of a maximal run.
                if i > 0 and j > 0 and pub_ids[i - 1] == priv_ids[j - 1]:
                    continue
                if pub_ids[i:i + threshold] != priv_ids[j:j + threshold]:
                    continue
                run = threshold
                priv_len = len(priv_ids)
                while i + run < pub_len and j + run < priv_len and pub_ids[i + run] == priv_ids[j + run]:
                    run += 1
                hit_toks = pub_toks[i:i + run]
                if is_excluded(pub_rel, priv_rel, hit_toks, rules):
                    continue
                hits.append({
                    'public': pub_rel,
                    'public_line': pub_lines[i],
                    'private': priv_rel,
                    'private_line': priv_lines[j],
                    'length': run,
                })

    hits.sort(key=lambda h: (h['public'], h['public_line'], h['private'], h['private_line'], -h['length']))
    return hits


def parse_args(argv=None):
    p = argparse.ArgumentParser(description='Scan public C/C++ sources for token runs shared with a private tree.')
    p.add_argument('--private', required=True, help='Path to private reference directory')
    p.add_argument('--public', default=str(REPO), help='Path to public source directory (default: repo root)')
    p.add_argument('--threshold', type=int, default=40, help='Minimum shared token run length (default: 40)')
    p.add_argument('--exclusions', default=None, help='Optional exclusions JSON path')
    return p.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    priv_dir = Path(args.private)
    pub_dir = Path(args.public)
    if not priv_dir.is_dir():
        print(f'error: private directory not found: {priv_dir}', file=sys.stderr)
        return 2
    if not pub_dir.is_dir():
        print(f'error: public directory not found: {pub_dir}', file=sys.stderr)
        return 2

    excl_path = None
    if args.exclusions is not None:
        excl_path = Path(args.exclusions)
        if not excl_path.is_file():
            print(f'error: exclusions file not found: {excl_path}', file=sys.stderr)
            return 2
    elif DEFAULT_EXCLUSIONS.is_file():
        excl_path = DEFAULT_EXCLUSIONS

    rules = load_exclusions(excl_path)
    hits = scan(pub_dir, priv_dir, threshold=args.threshold, exclusions=rules)
    for h in hits:
        print(f"{h['public']}:{h['public_line']} <-> {h['private']}:{h['private_line']} (len={h['length']} tokens)")
    print(f'leak scan: {len(hits)} hit(s)')
    return 1 if hits else 0


if __name__ == '__main__':
    sys.exit(main())
