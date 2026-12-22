"""Scan and verify the RECOMP_* environment switch registry.

    py -3.13 tools/switch_registry.py scan [--root DIR] [--registry PATH] [--write] [--stats]
    py -3.13 tools/switch_registry.py check [--root DIR] [--registry PATH]

Scans kit/source/game/src and kit/source/runtime/src for every RECOMP_* switch
read through getenv/_wgetenv/GetEnvironmentVariable* or wrapper helpers, lookup
tables, and dynamic format strings. Exit code 0 means pass.
"""
from __future__ import annotations

import argparse
import collections
import json
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SCAN_SUBDIRS = ("kit/source/game/src", "kit/source/runtime/src")
SOURCE_EXTS = {".c", ".h", ".cpp", ".hpp", ".cc", ".cxx", ".inl", ".inc"}
VALID_KINDS = ("setting", "test-hook", "debug", "tuning")
REQUIRED_FIELDS = ("name", "files", "default", "purpose", "area", "kind", "review")

# Direct OS / CRT environment readers and their env-name argument index.
BASE_ENV_APIS: dict[str, int] = {
    "getenv": 0,
    "_wgetenv": 0,
    "getenv_s": 2,
    "_wgetenv_s": 2,
    "GetEnvironmentVariable": 0,
    "GetEnvironmentVariableA": 0,
    "GetEnvironmentVariableW": 0,
}

# Known project wrapper helpers (also auto-discovered when present in source).
SEED_HELPERS: dict[str, int] = {
    "ma2_bot_getenv_cached": 0,
    "c7_on": 1,
    "env_on": 0,
    "env_int": 0,
    "env_or": 0,
    "env_or_ini": 0,
    "sp_env_on": 0,
    "dot_env": 0,
    "pc_setting": 3,
    "pc_switch": 0,
    "pc_switch_ex": 0,
    "pc_switch_text": 0,
    "pc_switch_choice": 0,
    "pc_switch_choice_ex": 0,
    "gpu_option": 0,
    "fb_option": 0,
    "input_trace_option": 1,
}

# Helpers whose unset value is implicitly "0" (boolean presence/flag readers).
ZERO_DEFAULT_HELPERS = {"env_on", "sp_env_on", "input_trace_option"}

# Helpers that take an explicit default/fallback argument at a known index.
FALLBACK_ARG_INDEX: dict[str, int] = {
    "c7_on": 3,
    "env_int": 1,
    "env_or": 1,
    "env_or_ini": 2,
    "dot_env": 1,
    "pc_setting": 4,
    "pc_switch": 3,
    "pc_switch_ex": 3,
    "pc_switch_text": 3,
    "pc_switch_choice": 5,
    "pc_switch_choice_ex": 5,
    "gpu_option": 1,
    "fb_option": 1,
}

COMMENT_OR_STRING_RE = re.compile(
    r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'",
    re.S,
)
RECOMP_TOKEN_RE = re.compile(r"\bRECOMP_[A-Z0-9_]+\b")
STRING_LIT_RE = re.compile(r"(?:L|u8|u|U)?\"((?:\\.|[^\"\\])*)\"")
FUNC_DEF_RE = re.compile(
    r"(?:^|\n)[ \t]*(?:static[ \t]+|inline[ \t]+|__inline[ \t]+|extern[ \t]+)*"
    r"(?:const[ \t]+)?(?:unsigned[ \t]+)?[A-Za-z_][A-Za-z0-9_ \t\*]*?"
    r"\b([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(([^;{}()]*)\)[ \t]*\{",
    re.M,
)


def strip_comments(text: str) -> str:
    """Strip C/C++ comments while preserving exact line numbers."""
    def _repl(match: re.Match[str]) -> str:
        s = match.group(0)
        if s.startswith("/"):
            return "\n" * s.count("\n")
        return s

    return COMMENT_OR_STRING_RE.sub(_repl, text)


def iter_source_files(root: Path) -> list[Path]:
    """Return sorted list of C/C++ source and header files under scan dirs."""
    files: list[Path] = []
    for sub in SCAN_SUBDIRS:
        base = root / sub
        if not base.is_dir():
            continue
        for p in sorted(base.rglob("*")):
            if p.is_file() and p.suffix.lower() in SOURCE_EXTS:
                files.append(p)
    return files


def extract_balanced(text: str, start: int, open_ch: str = "(", close_ch: str = ")") -> tuple[str, int]:
    """Extract substring inside balanced delimiters starting right after open_ch."""
    depth = 1
    i = start
    n = len(text)
    in_str: str | None = None
    while i < n and depth > 0:
        ch = text[i]
        if in_str:
            if ch == "\\":
                i += 2
                continue
            if ch == in_str:
                in_str = None
        else:
            if ch in ('"', "'"):
                in_str = ch
            elif ch == open_ch:
                depth += 1
            elif ch == close_ch:
                depth -= 1
        i += 1
    return text[start : i - 1], i


def split_args(arg_str: str) -> list[str]:
    """Split a C argument list on top-level commas."""
    args: list[str] = []
    cur: list[str] = []
    depth = 0
    in_str: str | None = None
    i = 0
    n = len(arg_str)
    while i < n:
        ch = arg_str[i]
        if in_str:
            cur.append(ch)
            if ch == "\\" and i + 1 < n:
                cur.append(arg_str[i + 1])
                i += 2
                continue
            if ch == in_str:
                in_str = None
        else:
            if ch in ('"', "'"):
                in_str = ch
                cur.append(ch)
            elif ch in "([{":
                depth += 1
                cur.append(ch)
            elif ch in ")]}":
                depth -= 1
                cur.append(ch)
            elif ch == "," and depth == 0:
                args.append("".join(cur).strip())
                cur = []
            else:
                cur.append(ch)
        i += 1
    tail = "".join(cur).strip()
    if tail:
        args.append(tail)
    return args


def discover_helpers(code_by_file: dict[str, str]) -> dict[str, int]:
    """Discover wrapper functions that forward a parameter to an env API."""
    helpers = dict(BASE_ENV_APIS)
    helpers.update(SEED_HELPERS)

    # Parse all function definitions once: (name, param_names, body).
    funcs: list[tuple[str, list[str], str]] = []
    for code in code_by_file.values():
        for m in FUNC_DEF_RE.finditer(code):
            fname = m.group(1)
            if fname in ("if", "for", "while", "switch", "catch"):
                continue
            raw_params = split_args(m.group(2))
            pnames: list[str] = []
            for rp in raw_params:
                pm = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?$", rp.strip())
                pnames.append(pm.group(1) if pm else "")
            body, _ = extract_balanced(code, m.end(), "{", "}")
            funcs.append((fname, pnames, body))

    # Fixed-point propagation to find wrappers and wrappers-of-wrappers.
    changed = True
    while changed:
        changed = False
        pat = re.compile(r"\b(" + "|".join(sorted(helpers, key=len, reverse=True)) + r")\s*\(")
        for fname, pnames, body in funcs:
            if fname in helpers or not pnames:
                continue
            for cm in pat.finditer(body):
                callee = cm.group(1)
                idx = helpers[callee]
                arg_str, _ = extract_balanced(body, cm.end())
                args = split_args(arg_str)
                if idx < len(args):
                    arg = args[idx].strip()
                    if arg in pnames:
                        helpers[fname] = pnames.index(arg)
                        changed = True
                        break
    return helpers


def find_array_recomp_literals(code: str, arr_name: str, near_pos: int) -> list[tuple[str, int]]:
    """Find RECOMP_* string literals in the initializer of array arr_name."""
    # Match declarations like: const char *env_names[...] = { ... };
    pat = re.compile(
        r"\b" + re.escape(arr_name) + r"\s*(?:\[[^\]]*\])?\s*=\s*\{",
        re.M,
    )
    best_match = None
    best_dist = None
    for m in pat.finditer(code):
        dist = abs(m.start() - near_pos)
        if m.start() <= near_pos and (best_dist is None or dist < best_dist):
            best_match = m
            best_dist = dist
    if not best_match:
        return []
    init_body, _ = extract_balanced(code, best_match.end(), "{", "}")
    base_offset = best_match.end()
    results: list[tuple[str, int]] = []
    for lm in STRING_LIT_RE.finditer(init_body):
        val = lm.group(1)
        if re.fullmatch(r"RECOMP_[A-Z0-9_]+", val):
            ln = code.count("\n", 0, base_offset + lm.start()) + 1
            results.append((val, ln))
    return results


def find_struct_table_recomp_literals(code: str, near_pos: int) -> list[tuple[str, int]]:
    """Find RECOMP_* string literals in static struct array tables in the file."""
    results: list[tuple[str, int]] = []
    seen: set[tuple[str, int]] = set()
    # Look for static <Type> <name>[...] = { ... }; before near_pos.
    pat = re.compile(r"\bstatic\s+[A-Za-z_][A-Za-z0-9_ \t\*]*\[[^\]]*\]\s*=\s*\{", re.M)
    for m in pat.finditer(code):
        if m.start() > near_pos:
            continue
        body, _ = extract_balanced(code, m.end(), "{", "}")
        if "RECOMP_" not in body:
            continue
        base_offset = m.end()
        for lm in STRING_LIT_RE.finditer(body):
            val = lm.group(1)
            if re.fullmatch(r"RECOMP_[A-Z0-9_]+", val):
                ln = code.count("\n", 0, base_offset + lm.start()) + 1
                key = (val, ln)
                if key not in seen:
                    seen.add(key)
                    results.append(key)
    return results


def resolve_dynamic_format(
    code: str,
    raw_code: str,
    var_name: str,
    call_pos: int,
    rel: str,
    call_line: int,
) -> tuple[list[tuple[str, int]], list[dict[str, object]]]:
    """Resolve snprintf/sprintf/swprintf RECOMP_* patterns writing to var_name."""
    window_start = max(0, call_pos - 600)
    window = code[window_start:call_pos]
    fmt_re = re.compile(
        r"\b(?:snprintf|sprintf|swprintf|_snprintf)\s*\(\s*"
        + re.escape(var_name)
        + r"\s*,([^;]*)\);",
        re.S,
    )
    matches = list(fmt_re.finditer(window))
    if not matches:
        return [], []
    m = matches[-1]
    fmt_args = split_args(m.group(1))
    # Find the format string literal containing RECOMP_.
    fmt_idx = None
    fmt_lit = None
    for idx, a in enumerate(fmt_args):
        lm = re.fullmatch(r"(?:L|u8|u|U)?\"([^\"]*RECOMP_[^\"]*)\"", a.strip())
        if lm:
            fmt_idx = idx
            fmt_lit = lm.group(1)
            break
    if fmt_lit is None:
        return [], []

    # Try to resolve a bounded %c pattern like "RECOMP_BOT_SP_ROOKIE_%c" with 'A' + (var - START).
    if fmt_lit.count("%c") == 1 and fmt_lit.count("%") == 1 and fmt_idx + 1 < len(fmt_args):
        expr = fmt_args[fmt_idx + 1]
        cm = re.search(r"'([A-Za-z0-9])'\s*\+\s*\(?\s*([A-Za-z_][A-Za-z0-9_]*)\s*-\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)?", expr)
        if cm:
            base_ch, idx_var, lo_sym = cm.group(1), cm.group(2), cm.group(3)
            # Look for guard: idx_var >= lo_sym && idx_var <= hi_sym
            gm = re.search(
                r"\b" + re.escape(idx_var) + r"\s*>=\s*" + re.escape(lo_sym)
                + r"\s*&&\s*" + re.escape(idx_var) + r"\s*<=\s*([A-Za-z_][A-Za-z0-9_]*)",
                window,
            )
            if gm:
                hi_sym = gm.group(1)
                # Try to count enum range if symbols share prefix and single-letter suffix (e.g. SP_RK_A..SP_RK_F).
                if len(lo_sym) == len(hi_sym) and lo_sym[:-1] == hi_sym[:-1] and hi_sym[-1] >= lo_sym[-1]:
                    count = ord(hi_sym[-1]) - ord(lo_sym[-1]) + 1
                    resolved = [
                        (fmt_lit.replace("%c", chr(ord(base_ch) + k)), call_line)
                        for k in range(count)
                    ]
                    return resolved, []

    return [], [{
        "file": f"{rel}:{call_line}",
        "pattern": fmt_lit,
        "reason": "dynamic format string could not be statically bounded",
    }]


def find_enclosing_params(code: str, pos: int) -> set[str]:
    """Return parameter names of the enclosing C function if pos is inside one."""
    best = None
    for m in FUNC_DEF_RE.finditer(code):
        if m.end() <= pos:
            best = m
        else:
            break
    if not best:
        return set()
    body, end_pos = extract_balanced(code, best.end(), "{", "}")
    if pos > end_pos:
        return set()
    pnames: set[str] = set()
    for rp in split_args(best.group(2)):
        pm = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?$", rp.strip())
        if pm:
            pnames.add(pm.group(1))
    return pnames


def scan_tree(root: Path) -> dict[str, object]:
    """Scan root for all RECOMP_* switches and return structured results + stats."""
    files = iter_source_files(root)
    raw_by_file: dict[str, str] = {}
    code_by_file: dict[str, str] = {}
    for p in files:
        rel = p.relative_to(root).as_posix()
        raw = p.read_text(encoding="utf-8", errors="replace")
        raw_by_file[rel] = raw
        code_by_file[rel] = strip_comments(raw)

    helpers = discover_helpers(code_by_file)
    call_pat = re.compile(r"\b(" + "|".join(sorted(helpers, key=len, reverse=True)) + r")\s*\(")

    # Stats tracking
    total_recomp_tokens = 0
    total_recomp_literals = 0
    unique_recomp_literals: set[str] = set()
    direct_api_switches: set[str] = set()

    # Switch occurrences: name -> list of (rel, line, helper_name, args_list)
    occurrences: dict[str, list[tuple[str, int, str, list[str]]]] = collections.defaultdict(list)
    unresolved: list[dict[str, object]] = []
    seen_unresolved: set[tuple[str, str]] = set()

    for rel, raw in raw_by_file.items():
        code = code_by_file[rel]
        total_recomp_tokens += len(RECOMP_TOKEN_RE.findall(raw))
        for lm in STRING_LIT_RE.finditer(code):
            val = lm.group(1)
            if "RECOMP_" in val:
                total_recomp_literals += 1
                for tok in RECOMP_TOKEN_RE.findall(val):
                    unique_recomp_literals.add(tok)

        for m in call_pat.finditer(code):
            fn = m.group(1)
            arg_str, after = extract_balanced(code, m.end())
            rest = code[after : after + 24].lstrip()
            # Skip function definitions / prototypes.
            if ("const char" in arg_str or "const wchar_t" in arg_str) and (
                rest.startswith("{") or rest.startswith(";")
            ):
                continue
            # Skip #define forwarding lines (e.g. #define getenv(n) ma2_bot_getenv_cached(n)).
            line_start = code.rfind("\n", 0, m.start()) + 1
            line_prefix = code[line_start : m.start()]
            if re.match(r"[ \t]*#[ \t]*define\b", line_prefix):
                continue

            line_no = code.count("\n", 0, m.start()) + 1
            args = split_args(arg_str)
            idx = helpers[fn]
            if idx >= len(args):
                continue
            env_arg = args[idx].strip()
            if env_arg in ("NULL", "nullptr", "0", ""):
                continue

            # Case 1: Direct string literal.
            lm = re.fullmatch(r"(?:L|u8|u|U)?\"([^\"]+)\"", env_arg)
            if lm:
                name = lm.group(1)
                if name.startswith("RECOMP_"):
                    occurrences[name].append((rel, line_no, fn, args))
                    if fn in BASE_ENV_APIS:
                        direct_api_switches.add(name)
                continue

            # Case 2: Expression containing one or more RECOMP_* string literals (e.g. ternary).
            inline_lits = [
                x.group(1)
                for x in STRING_LIT_RE.finditer(env_arg)
                if re.fullmatch(r"RECOMP_[A-Z0-9_]+", x.group(1))
            ]
            if inline_lits:
                for name in inline_lits:
                    occurrences[name].append((rel, line_no, fn, args))
                continue

            # Case 3: Parameter of the enclosing wrapper function (skip wrapper body).
            if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", env_arg):
                if env_arg in find_enclosing_params(code, m.start()):
                    continue

            # Case 4: Array lookup arr[i].
            am = re.fullmatch(r"([A-Za-z_][A-Za-z0-9_]*)\s*\[[^\]]+\]", env_arg)
            if am:
                arr_lits = find_array_recomp_literals(code, am.group(1), m.start())
                for name, ln in arr_lits:
                    occurrences[name].append((rel, ln, fn, args))
                continue

            # Case 5: Struct field lookup (e.g. d->env or g_c7.p[i].env).
            if "->" in env_arg or "." in env_arg:
                # g_c7.p[i].env re-reads previously registered c7_on pieces.
                if "g_c7." in env_arg:
                    continue
                tbl_lits = find_struct_table_recomp_literals(code, m.start())
                for name, ln in tbl_lits:
                    occurrences[name].append((rel, ln, fn, args))
                continue

            # Case 6: Local buffer formatted with snprintf/sprintf/swprintf.
            if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", env_arg):
                resolved, unres = resolve_dynamic_format(code, raw, env_arg, m.start(), rel, line_no)
                for name, ln in resolved:
                    occurrences[name].append((rel, ln, "snprintf+getenv", args))
                for u in unres:
                    key = (str(u["file"]), str(u["pattern"]))
                    if key not in seen_unresolved:
                        seen_unresolved.add(key)
                        unresolved.append(u)
                continue

            # Anything else that mentions RECOMP_ nearby is flagged as unresolved.
            if "RECOMP_" in env_arg:
                key = (f"{rel}:{line_no}", env_arg)
                if key not in seen_unresolved:
                    seen_unresolved.add(key)
                    unresolved.append({
                        "file": f"{rel}:{line_no}",
                        "pattern": env_arg,
                        "reason": "non-literal switch expression",
                    })

    # Also detect any snprintf/sprintf/swprintf with RECOMP_ format not already resolved.
    fmt_any_re = re.compile(
        r"\b(?:snprintf|sprintf|swprintf|_snprintf)\s*\(([^;]*\"[^\"]*RECOMP_[^\"]*\"[^;]*)\)",
        re.S,
    )
    for rel, code in code_by_file.items():
        for fm in fmt_any_re.finditer(code):
            fargs = split_args(fm.group(1))
            if len(fargs) < 3:
                continue
            buf_var = fargs[0].strip()
            fmt_str = None
            for a in fargs[1:]:
                lm = re.fullmatch(r"(?:L|u8|u|U)?\"([^\"]*RECOMP_[^\"]*)\"", a.strip())
                if lm and "%" in lm.group(1):
                    fmt_str = lm.group(1)
                    break
            if not fmt_str:
                continue
            # Check if this buffer was already resolved in a nearby getenv call.
            after_chunk = code[fm.end() : fm.end() + 200]
            if re.search(r"\bgetenv\s*\(\s*" + re.escape(buf_var) + r"\s*\)", after_chunk):
                continue
            ln = code.count("\n", 0, fm.start()) + 1
            key = (f"{rel}:{ln}", fmt_str)
            if key not in seen_unresolved:
                seen_unresolved.add(key)
                unresolved.append({
                    "file": f"{rel}:{ln}",
                    "pattern": fmt_str,
                    "reason": "RECOMP_ format string not linked to a resolved reader",
                })

    return {
        "occurrences": occurrences,
        "unresolved": sorted(unresolved, key=lambda x: (str(x["file"]), str(x["pattern"]))),
        "raw_by_file": raw_by_file,
        "stats": {
            "files_scanned": len(files),
            "total_recomp_tokens": total_recomp_tokens,
            "total_recomp_literals": total_recomp_literals,
            "unique_recomp_literals": len(unique_recomp_literals),
            "direct_api_switches": len(direct_api_switches),
            "unique_read_switches": len(occurrences),
            "unresolved_count": len(unresolved),
        },
    }


def _clean_comment(text: str) -> str:
    """Normalize a C/C++ comment into a clean one-line description."""
    s = re.sub(r"^/\*+|\*+/$", "", text.strip())
    s = re.sub(r"^//+\s*", "", s)
    s = re.sub(r"\s*\n\s*\*?\s*", " ", s)
    s = re.sub(r"\s+", " ", s).strip(" -:*;")
    if len(s) > 140:
        s = s[:137].rstrip(" ,;:-") + "..."
    return s


def _extract_nearby_comment(raw: str, line_no: int) -> str:
    """Extract an inline or immediately preceding comment for a line."""
    lines = raw.splitlines()
    if not (1 <= line_no <= len(lines)):
        return ""
    line = lines[line_no - 1]
    # Inline /* ... */ or // ... after the code on the same line.
    m = re.search(r"(?://(.*)|/\*(.*?)\*/)\s*$", line)
    if m:
        c = _clean_comment(m.group(0))
        if len(c) >= 6:
            return c
    # Immediately preceding comment line.
    if line_no >= 2:
        prev = lines[line_no - 2].strip()
        if prev.startswith("//") or (prev.startswith("/*") and prev.endswith("*/")):
            c = _clean_comment(prev)
            if len(c) >= 6:
                return c
    return ""


def _infer_area(name: str, files: list[str]) -> str:
    """Infer subsystem area from switch name and source file paths."""
    u = name.upper()
    paths = " ".join(files).lower()

    if u.startswith("RECOMP_BOT_") or "/bots/" in paths:
        return "bots"
    if u.startswith("RECOMP_SCENARIO") or "/scenario/" in paths:
        return "scenario"
    if any(k in u for k in ("_AUDIO", "_AC97", "_APU", "_DSP", "_VOICE", "_WMA", "_SOUND", "_MIXER", "_VOLUME")) or "/apu/" in paths or "/audio/" in paths or "audio_lifetime" in paths:
        return "audio"
    if any(k in u for k in ("_INPUT", "_MOUSE", "_KEYBOARD", "_INVERT_", "_RUMBLE", "_USB", "_GAMEPAD", "_PAD_", "_CONTROLLER", "_XINPUT", "_QTE_", "_BIND")) or "/input/" in paths or "/usb/" in paths:
        return "input"
    if any(k in u for k in ("_VBLANK", "_FRAME_LIMIT", "_FPS", "_HITCH", "_TICK", "_TIMING", "_CLOCK", "_SLEEP", "_PACE", "_FIXEDSTEP", "_DT_", "_TIME_")):
        return "timing"
    if any(k in u for k in ("_UPDATE_", "_REPORT_", "_RELAY", "_NET", "_LIVE", "_XNET", "_ONLINE")):
        return "network"
    if any(k in u for k in ("_FIRSTRUN", "_OVERLAY", "_CACHE_NAMESPACE", "_INSTALL", "_STORAGE", "_SHADER_PRELOAD")):
        return "installer"
    if any(k in u for k in ("_DOT_", "_TANK_", "_PHYSICS", "_COLLIS")):
        return "physics"
    if any(k in u for k in ("_NV2A", "_PB_", "_GPU", "_FB_", "_VSYNC", "_RENDER", "_SHADER", "_FMV", "_BINK", "_CINEMATIC", "_TEXTURE", "_DRAW_", "_WINDOW_", "_FULLSCREEN", "_SCALE_", "_PRESERVE_ASPECT", "_RT_", "_SURFACE", "_VERTEX", "_COMBINER", "_D3D", "_SWAP", "_PRESENT", "_SCANOUT", "_BACKBUFFER", "_VIEWPORT", "_FOG", "_STENCIL", "_ZBUF", "_CLEAR", "_MIP")) or "/video/" in paths or "/d3d/" in paths or "nv2a_" in paths or "bink_native" in paths or "ma2_cinematic" in paths or "pc_draw_distance" in paths:
        return "video"
    if any(k in u for k in ("_UI_", "_HUD", "_GUI", "_MENU", "_PROMPT", "_FONT", "_IMGUI", "_SHOW_FPS", "_PANEL")) or "pc_native_settings" in paths or "pc_settings" in paths or "pc_gui_bridge" in paths or "pc_prompts" in paths:
        return "ui"
    if "/kernel/" in paths or any(k in u for k in ("_HEAP", "_MEM", "_KERNEL", "_THREAD", "_WORKER", "_CS_", "_KEVENT", "_ASYNC_IO", "_TRAP", "_SEH", "_ICALL", "_UNIMPL", "_PAGE", "_STACK", "_POOL")):
        return "kernel"
    return "debug"


def _infer_kind(name: str, helpers_used: set[str]) -> str:
    """Classify switch into setting, test-hook, debug, or tuning."""
    u = name.upper()
    # Explicit test hooks
    if any(k in u for k in (
        "_TEST", "_PATHTEST", "_FORCE", "_FAKE", "_MOCK", "_SMOKE", "_HARNESS",
        "_CAPTURE", "_SHOT", "_HEADLESS", "_AUTO_", "_AUTOPILOT", "_QUIT_AFTER",
        "_EXIT_AFTER", "_FAIL_", "_SIMULATE", "_INJECT", "_REPLAY", "_REC_",
        "_REC", "_SP_SKILL", "_FIRSTRUN_HW", "_BOT_SP_FORCE", "_REPORT_UI_TEST",
        "_UI_TEST", "_SCENARIO_TEST", "_BENCH", "_SOAK", "_BOT_DEMO", "_BOT_FREEZE",
        "_BOT_SPAWN", "_BOT_STALL", "_BOT_WARP", "_BOT_TELEPORT", "_BOT_KILL",
    )):
        return "test-hook"

    # Explicit debug / trace / diagnostics
    if any(k in u for k in (
        "_TRACE", "_DIAG", "_LOG", "_DUMP", "_STATS", "_DEBUG", "_TRAP",
        "_PROFILE", "_WATCH", "_PROBE", "_HITCH", "_VERIFY", "_AUDIT",
        "_INSPECT", "_PRINT", "_WIREFRAME", "_VERBOSE", "_REPORT_", "_WARN",
        "_ASSERT", "_CHECK_", "_COUNTERS", "_METRICS", "_TELEMETRY", "_BREADCRUMB",
    )) or "input_trace_option" in helpers_used:
        return "debug"

    # Explicit user/runtime settings
    if helpers_used & {"pc_setting", "pc_switch", "pc_switch_ex", "pc_switch_text", "pc_switch_choice", "pc_switch_choice_ex", "env_or_ini"}:
        return "setting"

    # Tuning knobs (numeric parameters, thresholds, rates, cooldowns, limits)
    if any(k in u for k in (
        "_MS", "_SEC", "_HZ", "_FPS", "_RATE", "_SCALE", "_MULT", "_PCT",
        "_FACTOR", "_LIMIT", "_CAP", "_MIN", "_MAX", "_BUDGET", "_COOL",
        "_COOLDOWN", "_DELAY", "_TIMEOUT", "_INTERVAL", "_PERIOD", "_WINDOW",
        "_DIST", "_RANGE", "_RADIUS", "_TOL", "_BIAS", "_GAIN", "_WEIGHT",
        "_THRESH", "_MARGIN", "_SPEED", "_ACCEL", "_COUNT", "_SIZE", "_DEPTH",
        "_PAD", "_STEP", "_SLOP", "_DEADZONE", "_SENSITIVITY", "_VOLUME",
        "_QUALITY", "_DISTANCE", "_LEAD", "_AIM_", "_HOLD", "_WAIT", "_GRACE",
        "_STUCK", "_PRUNE", "_SMOOTH", "_BLEND", "_DECAY", "_BOOST", "_BONUS",
        "_PENALTY", "_FLOOR", "_CEIL", "_OFFSET", "_SLACK", "_EXTRA", "_BATCH",
        "_STRIDE", "_CHUNK", "_POOL", "_SLOTS", "_QUEUE", "_RING", "_TRIES",
        "_RETRIES", "_PASSES", "_ITERS",
    )) and not any(k in u for k in ("_WINDOW_WIDTH", "_WINDOW_HEIGHT", "_AUDIO_VOLUME", "_MOUSE_SENSITIVITY", "_DRAW_DISTANCE", "_TEXTURE_QUALITY", "_FMV_QUALITY", "_FRAME_LIMIT", "_RENDER_SCALE")):
        return "tuning"

    # Default: c7_on / feature switches are settings; pure env_int without tuning keyword is tuning.
    if "env_int" in helpers_used or "env_or" in helpers_used:
        return "tuning"
    return "setting"


def _infer_default(
    name: str,
    occs: list[tuple[str, int, str, list[str]]],
    raw_by_file: dict[str, str],
) -> tuple[str, bool]:
    """Infer default value from call sites; returns (default_str, needs_review)."""
    # 1. Check helpers with explicit fallback argument.
    for rel, line_no, fn, args in occs:
        if fn in FALLBACK_ARG_INDEX:
            fi = FALLBACK_ARG_INDEX[fn]
            if fi < len(args):
                val = args[fi].strip()
                # Strip surrounding quotes if string literal
                sm = re.fullmatch(r"(?:L|u8|u|U)?\"([^\"]*)\"", val)
                if sm:
                    return sm.group(1), False
                if re.fullmatch(r"-?[0-9]+(?:\.[0-9]+)?f?", val):
                    return val, False
                if val in ("NULL", "nullptr"):
                    return "unset", False
                if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", val):
                    return val, False

    # 2. Check main.c _putenv_s defaults: if (!getenv("RECOMP_X")) _putenv_s("RECOMP_X", "val");
    if "kit/source/game/src/main.c" in raw_by_file:
        m = re.search(
            r'if\s*\(\s*!\s*getenv\(\s*"' + re.escape(name) + r'"\s*\)\s*\)\s*_putenv_s\(\s*"'
            + re.escape(name) + r'"\s*,\s*"([^"]*)"\s*\)',
            raw_by_file["kit/source/game/src/main.c"],
        )
        if m:
            return m.group(1), False

    # 3. Check pc_native_settings.cpp env_names[] + values[] table.
    if "kit/source/game/src/pc_native_settings.cpp" in raw_by_file:
        raw_ns = raw_by_file["kit/source/game/src/pc_native_settings.cpp"]
        nm = re.search(r"env_names\[PC_SETTING_COUNT\]\s*=\s*\{([^}]+)\}", raw_ns)
        vm = re.search(r"values\[PC_SETTING_COUNT\]\s*=\s*\{([^}]+)\}", raw_ns)
        if nm and vm:
            names_list = [x.strip().strip('"') for x in nm.group(1).split(",")]
            vals_list = [x.strip() for x in vm.group(1).split(",")]
            if name in names_list:
                idx = names_list.index(name)
                if idx < len(vals_list):
                    return vals_list[idx], False

    # 4. Known table-driven defaults.
    for rel, line_no, fn, args in occs:
        if fn == "snprintf+getenv" and name.startswith("RECOMP_BOT_SP_ROOKIE_"):
            return "1", False
        if fn in ZERO_DEFAULT_HELPERS:
            return "0", False

    # 5. Inspect direct getenv/GetEnvironmentVariable line patterns.
    for rel, line_no, fn, args in occs:
        lines = raw_by_file[rel].splitlines()
        if not (1 <= line_no <= len(lines)):
            continue
        snippet = "\n".join(lines[max(0, line_no - 1) : min(len(lines), line_no + 3)])
        # Ternary fallback: e && *e ? atoi(e) : N  or  e ? atoi(e) : N  or  atof(e) : N
        tm = re.search(r"\?\s*(?:atoi|strtol|atof|strtod|strtoul)\([^)]*\)\s*:\s*([A-Za-z0-9_.\-+]+)", snippet)
        if tm:
            return tm.group(1), False
        # Default-on check: !e || *e != '0'  or  !(e && *e == '0')  or  e && *e == '0' -> off
        if re.search(r"!\s*[A-Za-z_]\w*\s*\|\|\s*\*[A-Za-z_]\w*\s*!=\s*'0'|strcmp\([^)]*,\s*\"0\"\s*\)\s*==\s*0|!\s*strcmp\([^)]*,\s*\"0\"\s*\)|\*[A-Za-z_]\w*\s*==\s*'0'", snippet):
            return "1", False
        # Default-off boolean check: if (getenv("...")) or e && *e && *e != '0' or strcmp(..., "1")
        if re.search(
            r"if\s*\(\s*getenv\(\s*\"" + re.escape(name) + r"\"\s*\)\s*\)"
            r"|getenv\(\s*\"" + re.escape(name) + r"\"\s*\)\s*!=\s*NULL"
            r"|\*[A-Za-z_]\w*\s*!=\s*'0'"
            r"|strcmp\([^)]*,\s*\"1\"\s*\)\s*==\s*0"
            r"|!\s*strcmp\([^)]*,\s*\"1\"\s*\)",
            snippet,
        ):
            return "0", False
        # Path / string override switches (unset by default)
        if any(name.endswith(sfx) for sfx in ("_FILE", "_PATH", "_DIR", "_LOG", "_DUMP", "_OUT", "_OVERLAY", "_RELAY", "_LIST", "_FILTER", "_MAP", "_SCENARIO", "_FORCE", "_ONLY", "_NAME", "_TAG")):
            return "unset", False

    # 6. Check if any occurrence is a simple boolean presence check on the line.
    for rel, line_no, fn, args in occs:
        lines = raw_by_file[rel].splitlines()
        if 1 <= line_no <= len(lines):
            line = lines[line_no - 1]
            if re.search(r"getenv\(\s*\"" + re.escape(name) + r"\"\s*\)", line) and ("if" in line or "?" in line):
                return "0", True

    return "unknown", True


def _infer_purpose(
    name: str,
    occs: list[tuple[str, int, str, list[str]]],
    raw_by_file: dict[str, str],
) -> tuple[str, bool]:
    """Build a concise one-line purpose from code context and comments."""
    # Check for c7_on(piece, env, ini, def) or pc_setting(ini, sec, key, env, ...)
    for rel, line_no, fn, args in occs:
        comment = _extract_nearby_comment(raw_by_file[rel], line_no)
        if fn == "pc_setting" and len(args) >= 4:
            sec = args[1].strip().strip('"')
            key = args[2].strip().strip('"')
            return f"Override [{sec}] {key} setting from environment.", False
        if fn == "env_or_ini" and len(args) >= 2:
            key = args[1].strip().strip('"')
            return f"Override [Display] {key} cinematic setting from environment.", False
        if fn == "pc_switch" or fn == "pc_switch_ex" or fn == "pc_switch_choice" or fn == "pc_switch_text":
            if len(args) >= 3:
                sec = args[1].strip().strip('"')
                key = args[2].strip().strip('"')
                if sec != "NULL" and key != "NULL":
                    if comment:
                        return f"Override [{sec}] {key}: {comment}", False
                    return f"Override [{sec}] {key} pipeline switch.", False
        if fn == "c7_on" and len(args) >= 3:
            piece = args[0].strip().strip('"')
            ini_key = args[2].strip().strip('"')
            if piece.startswith("RECOMP_") or piece in ("d->piece", "piece[sw]"):
                piece = ""
            if ini_key in ("d->ini", "key[sw]", "NULL", "0"):
                ini_key = ""
            if comment and not comment.startswith("batch ") and len(comment) >= 12:
                return comment, False
            if piece and ini_key:
                return f"Toggle bot module '{piece}' ([Bots] {ini_key}).", False
            if piece:
                return f"Toggle bot module '{piece}'.", False
        if fn == "snprintf+getenv" and name.startswith("RECOMP_BOT_SP_ROOKIE_"):
            sub = name[-1]
            return f"Toggle bot rookie surprise sub-behavior {sub} (0 disables).", False

    # Try any nearby comment across occurrences.
    for rel, line_no, fn, args in occs:
        comment = _extract_nearby_comment(raw_by_file[rel], line_no)
        if comment and len(comment) >= 10:
            return comment, False

    # Fallback: human-readable phrase derived from switch name and primary file.
    stem = name.removeprefix("RECOMP_").lower().replace("_", " ")
    primary_file = Path(occs[0][0]).name
    return f"Control {stem} in {primary_file}.", True


def build_registry(scan_result: dict[str, object], existing: dict[str, object] | None = None) -> dict[str, object]:
    """Build the switches.json payload, preserving curated fields from existing if given."""
    occurrences = scan_result["occurrences"]
    raw_by_file = scan_result["raw_by_file"]
    unresolved = scan_result["unresolved"]

    existing_by_name: dict[str, dict[str, object]] = {}
    if existing and isinstance(existing.get("switches"), list):
        for entry in existing["switches"]:
            if isinstance(entry, dict) and isinstance(entry.get("name"), str):
                existing_by_name[entry["name"]] = entry

    switches: list[dict[str, object]] = []
    for name in sorted(occurrences.keys()):
        occs = occurrences[name]
        files = sorted({f"{rel}:{ln}" for rel, ln, _, _ in occs})
        if name in existing_by_name:
            prev = existing_by_name[name]
            switches.append({
                "name": name,
                "files": files,
                "default": prev["default"],
                "purpose": prev["purpose"],
                "area": prev["area"],
                "kind": prev["kind"],
                "review": prev["review"],
            })
            continue

        helpers_used = {fn for _, _, fn, _ in occs}
        area = _infer_area(name, files)
        kind = _infer_kind(name, helpers_used)
        default_val, rev_def = _infer_default(name, occs, raw_by_file)
        purpose, rev_purp = _infer_purpose(name, occs, raw_by_file)
        review = bool(rev_def or rev_purp or default_val == "unknown")
        switches.append({
            "name": name,
            "files": files,
            "default": default_val,
            "purpose": purpose,
            "area": area,
            "kind": kind,
            "review": review,
        })

    return {
        "switches": switches,
        "unresolved": unresolved,
    }


def validate_registry_schema(data: object) -> list[str]:
    """Validate structure and required fields of switches.json."""
    errors: list[str] = []
    if not isinstance(data, dict) or not isinstance(data.get("switches"), list):
        return ["registry root must be a JSON object with a 'switches' list"]

    seen: set[str] = set()
    for i, entry in enumerate(data["switches"]):
        if not isinstance(entry, dict):
            errors.append(f"switches[{i}] is not an object")
            continue
        for field in REQUIRED_FIELDS:
            if field not in entry:
                errors.append(f"switches[{i}] ({entry.get('name', '?')}) missing field '{field}'")
        name = entry.get("name")
        if not isinstance(name, str) or not name.startswith("RECOMP_"):
            errors.append(f"switches[{i}] invalid name: {name!r}")
        elif name in seen:
            errors.append(f"duplicate switch entry: {name}")
        else:
            seen.add(name)
        files = entry.get("files")
        if not isinstance(files, list) or not files or not all(isinstance(f, str) and ":" in f for f in files):
            errors.append(f"{name}: 'files' must be a non-empty list of 'path:line' strings")
        if not isinstance(entry.get("default"), str):
            errors.append(f"{name}: 'default' must be a string")
        if not isinstance(entry.get("purpose"), str) or not entry["purpose"].strip():
            errors.append(f"{name}: 'purpose' must be a non-empty string")
        if not isinstance(entry.get("area"), str) or not entry["area"].strip():
            errors.append(f"{name}: 'area' must be a non-empty string")
        if entry.get("kind") not in VALID_KINDS:
            errors.append(f"{name}: 'kind' must be one of {VALID_KINDS}, got {entry.get('kind')!r}")
        if not isinstance(entry.get("review"), bool):
            errors.append(f"{name}: 'review' must be a boolean")

    if "unresolved" in data and not isinstance(data["unresolved"], list):
        errors.append("'unresolved' must be a list when present")
    return errors


def cmd_scan(args: argparse.Namespace) -> int:
    root = Path(args.root).resolve()
    registry_path = Path(args.registry).resolve() if args.registry else (root / "tools" / "switches.json")

    scan_result = scan_tree(root)
    existing = None
    if args.write and registry_path.is_file():
        existing = json.loads(registry_path.read_text(encoding="utf-8"))

    payload = build_registry(scan_result, existing=existing)
    if args.stats:
        stats = scan_result["stats"]
        for k, v in stats.items():
            print(f"{k}: {v}", file=sys.stderr)

    text = json.dumps(payload, indent=2, ensure_ascii=False) + "\n"
    if args.write:
        registry_path.parent.mkdir(parents=True, exist_ok=True)
        registry_path.write_text(text, encoding="utf-8", newline="\n")
        print(
            f"wrote {registry_path} ({len(payload['switches'])} switches, "
            f"{len(payload['unresolved'])} unresolved)"
        )
    else:
        sys.stdout.write(text)
    return 0


C7_ON_RE = re.compile(r'\bc7_on\(\s*"([^"]+)"\s*,\s*"(RECOMP_[A-Z0-9_]+)"')


def shared_c7_pieces(root: Path) -> dict[str, list[str]]:
    """Bot module names (the first argument of c7_on) used by more than one RECOMP_* switch. c7_on caches one value per
    module, so whichever of those switches is read first decides them all and the others are never consulted."""
    envs: dict[str, set[str]] = {}
    for path in iter_source_files(root):
        code = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
        for m in C7_ON_RE.finditer(code):
            envs.setdefault(m.group(1), set()).add(m.group(2))
    return {piece: sorted(v) for piece, v in sorted(envs.items()) if len(v) > 1}


def cmd_check(args: argparse.Namespace) -> int:
    root = Path(args.root).resolve()
    registry_path = Path(args.registry).resolve() if args.registry else (root / "tools" / "switches.json")

    if not registry_path.is_file():
        print(f"ERROR: registry file not found: {registry_path}", file=sys.stderr)
        return 1

    try:
        data = json.loads(registry_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        print(f"ERROR: failed to read {registry_path}: {exc}", file=sys.stderr)
        return 1

    schema_errors = validate_registry_schema(data)
    if schema_errors:
        for err in schema_errors:
            print(f"SCHEMA ERROR: {err}", file=sys.stderr)
        return 1

    scan_result = scan_tree(root)
    source_occs = scan_result["occurrences"]
    source_names = set(source_occs.keys())
    reg_names = {entry["name"] for entry in data["switches"]}

    missing = sorted(source_names - reg_names)
    stale = sorted(reg_names - source_names)

    src_unresolved = {
        (str(u["file"]), str(u["pattern"])) for u in scan_result["unresolved"]
    }
    reg_unresolved = {
        (str(u.get("file", "")), str(u.get("pattern", "")))
        for u in data.get("unresolved", [])
        if isinstance(u, dict)
    }
    missing_unresolved = sorted(src_unresolved - reg_unresolved)

    ok = True
    if missing:
        ok = False
        print(f"MISSING from registry ({len(missing)}):", file=sys.stderr)
        for name in missing:
            locs = sorted({f"{rel}:{ln}" for rel, ln, _, _ in source_occs[name]})
            print(f"  + {name} ({', '.join(locs[:3])})", file=sys.stderr)
    if stale:
        ok = False
        print(f"STALE in registry ({len(stale)}):", file=sys.stderr)
        for name in stale:
            print(f"  - {name}", file=sys.stderr)
    if missing_unresolved:
        ok = False
        print(f"UNTRACKED unresolved dynamic switches ({len(missing_unresolved)}):", file=sys.stderr)
        for loc, pat in missing_unresolved:
            print(f"  ? {loc}: {pat}", file=sys.stderr)

    shared = shared_c7_pieces(root)
    if shared:
        ok = False
        print(f"SHARED bot module names ({len(shared)}): each c7_on switch needs its own module name", file=sys.stderr)
        for piece, names in shared.items():
            print(f"  = '{piece}': {', '.join(names)}", file=sys.stderr)

    if not ok:
        return 1

    print(
        f"switch_registry: OK ({len(reg_names)} switches, "
        f"{len(src_unresolved)} unresolved)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="switch_registry.py",
        description="Scan and check RECOMP_* environment switches.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_scan = sub.add_parser("scan", help="Scan source trees for RECOMP_* switches.")
    p_scan.add_argument("--root", default=str(REPO), help="Repository root directory.")
    p_scan.add_argument("--registry", default=None, help="Path to switches.json.")
    p_scan.add_argument("--write", action="store_true", help="Write results to --registry.")
    p_scan.add_argument("--stats", action="store_true", help="Print scan statistics to stderr.")
    p_scan.set_defaults(func=cmd_scan)

    p_check = sub.add_parser("check", help="Verify switches.json matches source exactly.")
    p_check.add_argument("--root", default=str(REPO), help="Repository root directory.")
    p_check.add_argument("--registry", default=None, help="Path to switches.json.")
    p_check.set_defaults(func=cmd_check)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
