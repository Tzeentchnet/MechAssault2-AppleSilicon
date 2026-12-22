#!/usr/bin/env python3
"""fastcode_verify.py - offline check of FastCode tier 2 (T1-3/T1-4 register promotion).

    python -I tools/fastcode_verify.py <file.i> [<file.i> ...]

Each input is a recomp_fast_<n>.c preprocessed with /EP /DRECOMP_FAST_REGS=1
/DRECOMP_FAST_VERIFY (so the sync regions carry the markers __rp_b; ... __rp_e;).
For every promoted `sub_X__fast` body (one that has markers) it removes the
marked regions (the declarations, and each sync line with its publish/reload)
and checks what is left:
  * no TLS register token g_eax/g_ecx/g_edx/g_esp/g_ebx/g_esi/g_edi;
  * no `return`;
  * no call except to a pure function: a CRT/intrinsic on the list below, or a
    function defined in the same TU whose body has no TLS register token and
    calls only pure functions (fixpoint);
  * no call through an expression `(...)()`.
Prints counts and every violation (function, offending token). Exit 1 on any.
"""
import re, sys

GREG = re.compile(r'\bg_(eax|ecx|edx|esp|ebx|esi|edi)\b')
CALL = re.compile(r'\b([A-Za-z_]\w*)\s*\(')
PCALL = re.compile(r'\)\s*\(\s*\)')
KW = {'if', 'while', 'for', 'switch', 'sizeof', 'return', '__declspec', '__pragma', '_Pragma',
      'defined', '__alignof', '_Alignof', '__unaligned'}
CRT = {'sqrt', 'sqrtf', 'fabs', 'fabsf', 'sin', 'cos', 'tan', 'atan2', 'log2', 'ldexp', 'floor',
       'ceil', 'frexp', 'modf', 'memcpy', 'memset', 'memmove', 'fmod', 'pow', 'exp', 'log', 'atan', 'asin', 'acos'}
CRT_PREFIX = ('_mm_', '__builtin', '_rot', '_byteswap', '_BitScan', '__popcnt', '__lzcnt', '_tzcnt')
FAST = re.compile(r'^sub_[0-9A-F]{8}__fast$')


def defs(text):
    """Top-level function definitions: name -> body text."""
    out, depth, i, n, start, hdr_from = {}, 0, 0, len(text), 0, 0
    while i < n:
        c = text[i]
        if c == '{':
            if depth == 0:
                hdr = text[hdr_from:i].strip()
                start = i
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                if hdr.endswith(')'):
                    # name = identifier before the '(' matching the final ')'
                    d, j = 0, len(hdr) - 1
                    while j >= 0:
                        if hdr[j] == ')':
                            d += 1
                        elif hdr[j] == '(':
                            d -= 1
                            if d == 0:
                                break
                        j -= 1
                    m = re.search(r'([A-Za-z_]\w*)\s*$', hdr[:j])
                    if m:
                        out[m.group(1)] = text[start + 1:i]
                hdr_from = i + 1
        elif c == ';' and depth == 0:
            hdr_from = i + 1
        i += 1
    return out


def is_crt(name):
    return name in CRT or name.startswith(CRT_PREFIX)


def main():
    bad, nprom, nfast = 0, 0, 0
    for path in sys.argv[1:]:
        text = open(path, encoding='latin-1').read()
        fns = defs(text)
        helpers = {k: v for k, v in fns.items() if not FAST.match(k)}
        pure = set()
        changed = True
        while changed:
            changed = False
            for k, v in helpers.items():
                if k in pure or GREG.search(v) or PCALL.search(v):
                    continue
                if all(m.group(1) in KW or m.group(1) in pure or is_crt(m.group(1)) or m.group(1) == k
                       for m in CALL.finditer(v)):
                    pure.add(k); changed = True
        fb = 0
        for k, v in fns.items():
            if not FAST.match(k):
                continue
            nfast += 1
            if '__rp_b' not in v:
                continue
            nprom += 1
            rest = re.sub(r'__rp_b;.*?(__rp_e;|$)', ' ', v, flags=re.S)
            errs = ['tls:' + m.group(0) for m in GREG.finditer(rest)]
            errs += ['return'] if re.search(r'\breturn\b', rest) else []
            errs += ['call:' + m.group(1) for m in CALL.finditer(rest)
                     if m.group(1) not in KW and m.group(1) not in pure and not is_crt(m.group(1))]
            errs += ['pcall'] if PCALL.search(rest) else []
            if errs:
                fb += 1
                print('%s %s: %s' % (path.rsplit('\\', 1)[-1], k, sorted(set(errs))[:6]))
        bad += fb
        print('%s: fast=%d promoted_total=%d bad=%d pure_helpers=%d' % (path.rsplit('\\', 1)[-1], nfast, nprom, fb, len(pure)))
    print('TOTAL fast=%d promoted=%d bad=%d' % (nfast, nprom, bad))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
