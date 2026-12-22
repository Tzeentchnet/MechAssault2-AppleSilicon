"""Copies named top-level definitions out of a C/C++ source file, so a fuzz harness can compile a loader's own
code without its translation unit (which pulls in the recompiled game, the renderer or the editor UI).

    py -3.13 tests/fuzz/slice.py SOURCE NAME [NAME ...] > out.inc

A top-level item is a function, a struct/union/enum/typedef, a variable or a #define. An item is taken when it
defines one of the NAMEs; items are written in source order, each wrapped in the namespaces it sits in. A '#line'
directive before each item keeps compiler and sanitizer reports pointing at the shipped file.
"""
import re
import sys
from pathlib import Path

IDENT = re.compile(r'[A-Za-z_]\w*')
KEYWORDS = {'if', 'for', 'while', 'switch', 'return', 'sizeof', 'static', 'const', 'struct', 'union', 'enum', 'typedef',
            'inline', 'extern', 'unsigned', 'signed', 'volatile', 'void', 'int', 'char', 'long', 'short', 'float', 'double',
            'bool', 'auto', 'constexpr', 'class', 'template', 'typename', 'operator', 'noexcept', 'override', 'virtual'}


def _skip_literal(s, i):
    """i at a quote: index after the literal."""
    q = s[i]
    i += 1
    while i < len(s) and s[i] != q:
        i += 2 if s[i] == '\\' else 1
    return i + 1


def _blank_code(s):
    """The source with comments, string and char literals replaced by spaces (same length, newlines kept)."""
    out = list(s)
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == '/' and i + 1 < n and s[i + 1] == '/':
            j = s.find('\n', i)
            j = n if j < 0 else j
            for k in range(i, j): out[k] = ' '
            i = j
        elif c == '/' and i + 1 < n and s[i + 1] == '*':
            j = s.find('*/', i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != '\n': out[k] = ' '
            i = j
        elif c == 'R' and s.startswith('R"', i) and (i == 0 or not (s[i - 1].isalnum() or s[i - 1] == '_')):
            m = re.match(r'R"([^(\s]*)\(', s[i:])
            end = s.find(')' + m.group(1) + '"', i) if m else -1
            j = n if end < 0 else end + len(m.group(1)) + 2
            for k in range(i + 1, j):
                if out[k] != '\n': out[k] = ' '
            i = j
        elif c in '"\'':
            if c == "'" and i > 0 and s[i - 1].isalnum() and i + 1 < n and s[i + 1].isalnum():
                b = i
                while b > 0 and (s[b - 1].isalnum() or s[b - 1] == '_'): b -= 1
                if s[b].isdigit():   # 1'000 digit separator (not L'x' or u8'x')
                    i += 1
                    continue
            j = _skip_literal(s, i)
            for k in range(i + 1, min(j - 1, n)):
                if out[k] != '\n': out[k] = ' '
            i = j
        else:
            i += 1
    return ''.join(out)


def items(text):
    """(start, end, names, namespaces) for every top-level item."""
    code = _blank_code(text)
    n = len(code)
    res = []
    ns = []            # open namespace / extern "C" blocks: (brace depth they opened at, prefix text)
    depth = 0
    i = 0
    start = 0
    while i < n:
        c = code[i]
        if depth == len(ns) and code[i] == '#' and code[start:i].strip() == '':
            j = i
            while True:
                e = code.find('\n', j)
                e = n if e < 0 else e
                if code[e - 1:e] == '\\' or (e > 0 and code[e - 1] == '\r' and code[e - 2:e - 1] == '\\'):
                    j = e + 1
                    continue
                break
            line = text[i:e]
            m = re.match(r'#\s*define\s+(\w+)', line)
            res.append((i, e, {m.group(1)} if m else set(), [p for _, p in ns], 'pp'))
            i = start = e + 1
            continue
        if c == '{':
            if depth == len(ns):
                h = code[start:i].strip()   # comments and literals blanked: extern "C" reads extern " "
                if re.fullmatch(r'namespace(\s+[\w:]+)?', h) or re.fullmatch(r'extern\s+"\s*"', h):
                    ns.append((depth + 1, text[start:i].strip().splitlines()[-1].strip()))
                    depth += 1
                    i += 1
                    start = i
                    continue
            depth += 1
        elif c == '}':
            if ns and depth == ns[-1][0]:
                ns.pop()
                depth -= 1
                i += 1
                start = i
                continue
            depth -= 1
            if depth == len(ns):
                head = code[start:code.find('{', start)]
                is_decl = re.search(r'\b(struct|union|enum|class|typedef)\b|=\s*$', head) is not None and '(' not in head.split('=')[0][-1:]
                fn = re.search(r'\)\s*(const\s*)?(noexcept\s*)?(->[^{]*)?$', head.rstrip()) is not None
                if is_decl and not fn:
                    j = code.find(';', i)
                    i = n if j < 0 else j
                res.append((start, i + 1, _names(code[start:i + 1]), [p for _, p in ns], 'item'))
                i += 1
                start = i
                continue
        elif c == ';' and depth == len(ns):
            res.append((start, i + 1, _names(code[start:i + 1]), [p for _, p in ns], 'item'))
            start = i + 1
        i += 1
    return res


def _names(code):
    names = set()
    brace = code.find('{')
    head = code if brace < 0 else code[:brace]
    # function: the identifier right before the first '(' of the head
    m = re.search(r'(~?[A-Za-z_][\w:]*)\s*\(', head)
    if m and not re.search(r'\b(typedef|struct|union|enum)\b', head.split('(')[0]):
        names.add(m.group(1).split('::')[-1])
    # struct/union/enum tag
    for m in re.finditer(r'\b(?:struct|union|enum|class)\s+(\w+)', head):
        names.add(m.group(1))
    # typedef names / variables: identifiers before ';' '=' '[' ',' at the top level of the declarator list
    tail = code if brace < 0 else code[code.rfind('}') + 1:]
    if brace < 0 and '(' in head and not re.search(r'\btypedef\b', head):
        tail = ''   # a function declaration
    for m in re.finditer(r'(\w+)\s*(?:\[[^\]]*\]\s*)*(?=[;=,\[)])', tail):
        if m.group(1) not in KEYWORDS:
            names.add(m.group(1))
    if brace >= 0 and re.search(r'=\s*$', head):
        for m in re.finditer(r'(\w+)\s*(?:\[[^\]]*\]\s*)*=\s*$', head):
            names.add(m.group(1))
    if brace < 0 and re.search(r'\btypedef\b', code):
        m = re.search(r'(\w+)\s*(?:\[[^\]]*\]\s*)*;\s*$', code) or re.search(r'\(\s*\*\s*(\w+)\s*\)', code)
        if m: names.add(m.group(1))
    return names


def slice_source(path, wanted):
    text = Path(path).read_text(encoding='utf-8', errors='replace')
    wanted = set(wanted)
    found = set()
    out = []
    for start, end, names, ns, kind in items(text):
        hit = names & wanted
        if not hit:
            continue
        found |= hit
        body = text[start:end].strip('\n')
        lead = len(text[start:end]) - len(text[start:end].lstrip('\n'))
        line = text.count('\n', 0, start + lead) + 1
        chunk = '#line %d "%s"\n%s\n' % (line, Path(path).as_posix(), body)
        for p in reversed(ns):
            chunk = '%s {\n%s}\n' % (p, chunk)
        out.append(chunk)
    missing = wanted - found
    if missing:
        raise SystemExit('slice.py: %s: not found: %s' % (path, ', '.join(sorted(missing))))
    return ''.join(out)


if __name__ == '__main__':
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    sys.stdout.write(slice_source(sys.argv[1], sys.argv[2:]))
