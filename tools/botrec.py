#!/usr/bin/env python3
"""Reader for the bot recorder's .botrec files (src/bots/ma2_bot_rec.c).

The recording keeps, every recorded frame, the world view, every bot's whole Bot / BotCtrl / brain,
the brain's team tables, and the game's own actor / AI / flight component / player / input objects
of every bot and human, plus every command sent, drive call and c7_add between frames.
Struct layouts are read from the C sources (MSVC x64 rules) and checked against the sizes the
recording states.

  botrec.py info   REC                       what is in it: matches, bots, time span, sizes
  botrec.py at     REC T [--bot N] [--full]  the whole picture at game time T (every bot + human)
  botrec.py series REC --bot N --f EXPR[,EXPR...] [--t0 --t1 --every S]
  botrec.py find   REC --expr EXPR [--bot N] [--t0 --t1]   spans where EXPR holds, per bot
  botrec.py diff   REC --bot N --stream comp --a T1 --b T2  what changed (named fields or guest offsets)
  botrec.py events REC [--bot N] [--t0 --t1] [--grep RE]  behaviour counters as they fire

Expressions (series / find) see, per bot: v (its Ma2PlayerView), b (Bot), c (BotCtrl), o (order),
s (status), br (brain), w (Ma2World), t, sp (horizontal speed), ev (this frame's events, dict
'piece.counter' -> sum), cmd (dict id -> last value), drv (list "M2345"), desc (brain status), and
g('comp', 0x90, 'f') for guest bytes (kinds actor ai comp player beh; types f I i H h B b d).
Humans are bots 12..15 (h0..h3) for the guest objects.
"""
import argparse, ctypes, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'kit', 'source', 'game', 'src', 'bots')
KINDS = {1: 'world', 2: 'bot', 3: 'brain', 4: 'actor', 5: 'ai', 6: 'comp', 7: 'player', 8: 'beh', 9: 'table'}
GKINDS = {'actor': 4, 'ai': 5, 'comp': 6, 'player': 7, 'beh': 8}
MAX_BOTS, GLOBAL = 12, 16

# ---------------------------------------------------------------- C layout (MSVC x64)
BASE = {
    'char': (1, 'b'), 'signed char': (1, 'b'), 'unsigned char': (1, 'B'), 'uint8_t': (1, 'B'), 'int8_t': (1, 'b'), 'bool': (1, 'B'), '_Bool': (1, 'B'),
    'short': (2, 'h'), 'unsigned short': (2, 'H'), 'uint16_t': (2, 'H'), 'int16_t': (2, 'h'), 'wchar_t': (2, 'H'),
    'int': (4, 'i'), 'signed': (4, 'i'), 'unsigned': (4, 'I'), 'unsigned int': (4, 'I'), 'uint32_t': (4, 'I'), 'int32_t': (4, 'i'),
    'long': (4, 'i'), 'unsigned long': (4, 'I'), 'DWORD': (4, 'I'), 'BOOL': (4, 'i'), 'float': (4, 'f'), 'LONG': (4, 'i'), 'UINT': (4, 'I'),
    'double': (8, 'd'), 'int64_t': (8, 'q'), 'uint64_t': (8, 'Q'), 'long long': (8, 'q'), 'unsigned long long': (8, 'Q'),
    'size_t': (8, 'Q'), 'ptrdiff_t': (8, 'q'), 'uintptr_t': (8, 'Q'), 'LARGE_INTEGER': (8, 'q'),
}


class CType:
    def __init__(self, name, size, align, fmt=None, fields=None):
        self.name, self.size, self.align, self.fmt, self.fields = name, size, align, fmt, fields   # fields: [(name, off, ctype, dims)]


def strip_c(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', ' ', text)
    return text


class Layouts:
    def __init__(self, files):
        self.consts, self.types, self.enums, self.tables = {}, {}, {}, {}
        for k, (sz, f) in BASE.items():
            self.types[k] = CType(k, sz, sz, f)
        texts = []
        for f in files:
            raw = open(f, encoding='utf-8', errors='replace').read()
            for m in re.finditer(r'^\s*#\s*define\s+(\w+)\s+([^\n]+)', raw, re.M):
                self.consts.setdefault(m.group(1), strip_c(m.group(2)).strip())
            texts.append(strip_c(re.sub(r'^\s*#[^\n]*', ' ', raw, flags=re.M)))
        for t in texts:
            for m in re.finditer(r'\benum\s*(\w*)\s*\{([^}]*)\}', t):
                v, names = -1, {}
                for item in m.group(2).split(','):
                    item = item.strip()
                    if not item:
                        continue
                    if '=' in item:
                        n, e = item.split('=', 1); n = n.strip()
                        try:
                            v = self.ev(e)
                        except Exception:
                            v += 1
                    else:
                        n = item; v += 1
                    self.consts[n] = str(v); names[v] = n
                key = m.group(1) or (min(names.values(), key=len) if names else '')
                self.enums.setdefault(key, {}).update(names)
                if m.group(1):
                    self.types['enum ' + m.group(1)] = self.types['int']
                    self.types[m.group(1)] = self.types['int']
        for t in texts:
            for m in re.finditer(r'typedef\s+enum\s*\w*\s*\{[^}]*\}\s*(\w+)\s*;', t):
                self.types[m.group(1)] = self.types['int']
        for t in texts:
            self.scan(t)

    def ev(self, e):
        e = e.strip()
        for _ in range(8):
            e2 = re.sub(r'\b([A-Za-z_]\w*)\b', lambda m: '(' + self.consts[m.group(1)] + ')' if m.group(1) in self.consts else m.group(1), e)
            if e2 == e:
                break
            e = e2
        e = re.sub(r'(\d)[uUlL]+\b', r'\1', e)
        e = re.sub(r'\(\s*(?:size_t|int|unsigned|uint32_t)\s*\)', '', e)
        return int(eval(e, {'__builtins__': {}}, {}))

    def scan(self, t):
        i = 0
        pat = re.compile(r'\b(typedef\s+)?struct\s+(\w*)\s*\{|\bstatic\s+(?:const\s+)?(\w[\w ]*?)\s+(\**\s*g_\w+)\s*((?:\[[^\]]*\]\s*)*);')
        while True:
            m = pat.search(t, i)
            if not m:
                return
            if m.group(3) is not None and not m.group(0).lstrip().startswith('typedef'):
                typ = self.types.get(m.group(3).strip())
                name = m.group(4).strip()
                if typ and not name.startswith('*'):
                    try:
                        dims = [self.ev(d) for d in re.findall(r'\[([^\]]*)\]', m.group(5))]
                        self.tables[name] = (typ, dims)
                    except Exception:
                        pass
                i = m.end(); continue
            body, end = self.braces(t, m.end() - 1)
            tail = t[end:t.index(';', end)]
            try:
                st = self.struct(m.group(2) or None, body)
            except Exception as ex:
                self.bad = getattr(self, 'bad', []) + ['%s: %s' % (m.group(2) or 'anon', ex)]
                i = end; continue
            if m.group(2):
                self.types[m.group(2)] = st; self.types['struct ' + m.group(2)] = st
            pre = t[max(0, m.start() - 40):m.start()]
            for d in tail.split(','):
                d = d.strip()
                if not d:
                    continue
                dn = re.match(r'(\**)\s*(\w+)((?:\s*\[[^\]]*\])*)', d)
                if not dn:
                    continue
                if m.group(1):
                    self.types[dn.group(2)] = st
                elif re.search(r'\bstatic\s*$', pre) and not dn.group(1):
                    try:
                        self.tables[dn.group(2)] = (st, [self.ev(x) for x in re.findall(r'\[([^\]]*)\]', dn.group(3))])
                    except Exception:
                        pass
            i = end

    @staticmethod
    def braces(t, at):
        depth = 0
        for j in range(at, len(t)):
            if t[j] == '{':
                depth += 1
            elif t[j] == '}':
                depth -= 1
                if depth == 0:
                    return t[at + 1:j], j + 1
        raise ValueError('unbalanced')

    def struct(self, name, body):
        fields, off, align = [], 0, 1
        decls, depth, cur = [], 0, ''
        for ch in body:
            if ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
            if ch == ';' and depth == 0:
                decls.append(cur); cur = ''
            else:
                cur += ch
        for d in decls:
            d = ' '.join(d.split())
            if not d:
                continue
            m = re.match(r'(?:const\s+)?(?:volatile\s+)?struct\s*(\w*)\s*\{', d)
            if m:
                inner, end = self.braces(d, d.index('{'))
                typ = self.struct(m.group(1) or None, inner)
                if m.group(1):
                    self.types[m.group(1)] = typ
                rest = d[end:]
            else:
                d2 = re.sub(r'\b(?:const|volatile)\b\s*', '', d)
                m = re.match(r'((?:struct|enum)\s+\w+|(?:(?:unsigned|signed|long|short|int|char|double|float)\b\s*)+|\w+)\s*(.*)$', d2)
                if not m:
                    raise ValueError('cannot parse %r' % d)
                tn = ' '.join(m.group(1).split())
                rest = m.group(2)
                if tn not in self.types and tn.endswith(' int') and tn != 'int':
                    tn = tn[:-4]
                typ = self.types.get(tn) or self.types.get(tn.replace('struct ', ''))
                if typ is None and '(' not in rest and not rest.strip().startswith('*'):
                    raise ValueError('unknown type %r in %s' % (tn, name))
            for dc in self.split_decl(rest):
                if '(' in dc:     # function pointer
                    nm = re.search(r'\(\s*\*\s*(\w+)', dc)
                    ft, dims, fname = self.types['uintptr_t'], [], nm.group(1) if nm else '?'
                else:
                    dm = re.match(r'(\**)\s*(\w+)((?:\s*\[[^\]]*\])*)\s*$', dc)
                    if not dm:
                        raise ValueError('cannot parse declarator %r' % dc)
                    fname = dm.group(2)
                    ft = self.types['uintptr_t'] if dm.group(1) else typ
                    dims = [self.ev(x) for x in re.findall(r'\[([^\]]*)\]', dm.group(3))]
                a = min(ft.align, 8)
                off = (off + a - 1) // a * a
                n = 1
                for x in dims:
                    n *= x
                fields.append((fname, off, ft, dims))
                off += ft.size * n
                align = max(align, a)
        size = (off + align - 1) // align * align
        return CType(name or 'anon', size, align, None, fields)

    @staticmethod
    def split_decl(s):
        out, depth, cur = [], 0, ''
        for ch in s:
            if ch in '([':
                depth += 1
            elif ch in ')]':
                depth -= 1
            if ch == ',' and depth == 0:
                out.append(cur.strip()); cur = ''
            else:
                cur += ch
        if cur.strip():
            out.append(cur.strip())
        return out


class View:
    """Lazy field access onto bytes with a CType: v.pos.x, v.players[3].hp ..."""
    __slots__ = ('_t', '_b', '_o')

    def __init__(self, t, buf, off=0):
        object.__setattr__(self, '_t', t); object.__setattr__(self, '_b', buf); object.__setattr__(self, '_o', off)

    def __getattr__(self, k):
        for (n, off, ft, dims) in self._t.fields:
            if n == k:
                return value(ft, dims, self._b, self._o + off)
        raise AttributeError(k)

    def __repr__(self):
        return '{' + ', '.join('%s=%s' % (n, fmtv(getattr(self, n))) for (n, _, _, d) in self._t.fields[:12]) + '}'


def value(ft, dims, buf, off):
    if dims:
        n = dims[0]
        sub = dims[1:]
        step = ft.size
        for x in sub:
            step *= x
        if ft.fmt in ('b', 'B') and ft.size == 1 and not sub and ft.name in ('char',):
            raw = bytes(buf[off:off + n]); return raw.split(b'\0')[0].decode('latin-1')
        return [value(ft, sub, buf, off + i * step) for i in range(n)]
    if ft.fmt:
        if off + ft.size > len(buf):
            return None
        return struct.unpack_from('<' + ft.fmt, buf, off)[0]
    return View(ft, buf, off)


def fmtv(x):
    if isinstance(x, float):
        return '%.3f' % x if abs(x) < 1e6 else '%.4g' % x
    if isinstance(x, View) and [f[0] for f in x._t.fields] == ['x', 'y', 'z']:
        return '(%.1f,%.1f,%.1f)' % (x.x, x.y, x.z)
    return str(x)


def flatten(ft, buf, off, prefix, out, skip_zero=True, depth=0):
    for (n, o, t, dims) in ft.fields:
        path = prefix + n
        if dims and t.name == 'char' and len(dims) == 1:
            s = value(t, dims, buf, off + o)
            if s or not skip_zero:
                out.append((path, repr(s)))
            continue
        cnt = 1
        for x in dims:
            cnt *= x
        for i in range(cnt):
            p = path + ('[%d]' % i if dims else '')
            ao = off + o + i * t.size
            if t.fmt:
                v = struct.unpack_from('<' + t.fmt, buf, ao)[0] if ao + t.size <= len(buf) else None
                if v or not skip_zero:
                    out.append((p, ('%08X' % v) if t.fmt in 'IQ' and isinstance(v, int) and v > 0xFFFF else fmtv(v)))
            elif depth < 6:
                flatten(t, buf, ao, p + '.', out, skip_zero, depth + 1)


# ---------------------------------------------------------------- container
class Decomp:
    """cabinet.dll Compression API, any algorithm the recorder used (2 MSZIP, 4 XPRESS-Huffman, 5 LZMS)."""
    def __init__(self):
        self.h = {}
        self.cab = ctypes.WinDLL('cabinet.dll')
        self.f = self.cab.Decompress
        self.f.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]

    def __call__(self, data, raw_len, algo):
        h = self.h.get(algo)
        if h is None:
            h = ctypes.c_void_p()
            if not self.cab.CreateDecompressor(algo, None, ctypes.byref(h)):
                raise RuntimeError('no decompressor for algorithm %d' % algo)
            self.h[algo] = h
        out = ctypes.create_string_buffer(raw_len)
        got = ctypes.c_size_t(0)
        if not self.f(h, data, len(data), out, raw_len, ctypes.byref(got)):
            raise RuntimeError('cannot unpack a block (cabinet.dll algorithm %d)' % algo)
        return out.raw[:got.value]


def records(path):
    dec = Decomp()
    with open(path, 'rb') as f:
        if f.read(8) != b'MA2BREC1':
            raise SystemExit('not a .botrec file')
        while True:
            h = f.read(16)
            if len(h) < 16:
                return
            magic, raw_len, comp_len, algo = struct.unpack('<4I', h)
            data = f.read(comp_len)
            if magic != 0x31425242 or len(data) < comp_len:
                return       # cut short (the game was still writing / was killed)
            buf = dec(data, raw_len, algo) if algo else data
            i = 0
            while i + 8 <= len(buf):
                typ, sub, rid, ln = struct.unpack_from('<BBHI', buf, i)
                yield typ, sub, rid, buf[i + 8:i + 8 + ln]
                i += 8 + ln


def varint(b, i):
    v = s = 0
    while True:
        c = b[i]; i += 1
        v |= (c & 0x7F) << s; s += 7
        if c < 0x80:
            return v, i


class State:
    def __init__(self):
        self.info, self.match, self.strs, self.blobs, self.addr = {}, {}, {}, {}, {}
        self.t, self.step, self.key = None, 0, 0
        self.events, self.cmds, self.drv, self.desc, self.notes = {}, {}, {}, {}, []

    def apply(self, typ, sub, rid, p):
        if typ == 1:
            self.info = dict(l.split('=', 1) for l in p.decode('latin-1').splitlines() if '=' in l)
        elif typ == 2:
            self.strs[rid] = p.decode('latin-1').replace('\t', '.')
        elif typ == 3:
            self.match = dict(l.split('=', 1) for l in p.decode('latin-1').splitlines() if '=' in l)
        elif typ == 5:
            addr, size, key = struct.unpack_from('<IIB', p, 0)
            k = (sub, rid)
            cur = self.blobs.get(k)
            if key or cur is None or len(cur) != size:
                cur = bytearray(size); self.blobs[k] = cur
            self.addr[k] = addr
            i, pos = 9, 0
            while i < len(p):
                z, i = varint(p, i); n, i = varint(p, i)
                pos += z
                cur[pos:pos + n] = p[i:i + n]
                i += n; pos += n
        elif typ == 6:
            n = struct.unpack_from('<H', p, 0)[0]
            d = self.events.setdefault(rid, {})
            for j in range(n):
                cid, calls, sm = struct.unpack_from('<HHf', p, 2 + j * 8)
                nm = self.strs.get(cid, str(cid))
                c0, s0 = d.get(nm, (0, 0.0))
                d[nm] = (c0 + calls, s0 + sm)
        elif typ == 7:
            nsteps, n = struct.unpack_from('<HB', p, 0)
            d = {}
            for j in range(n):
                cid, steps, last, lo, hi = struct.unpack_from('<BHfff', p, 3 + j * 15)
                d[cid] = (steps, last, lo, hi)
            self.cmds[rid] = (nsteps, d)
        elif typ == 8:
            n = p[0]
            self.drv[rid] = ['%s%d x%d' % (chr(p[1 + j * 7]), struct.unpack_from('<I', p, 2 + j * 7)[0], struct.unpack_from('<H', p, 6 + j * 7)[0]) for j in range(n)]
        elif typ == 9:
            self.desc[rid] = p.decode('latin-1')
        elif typ == 11:
            self.notes.append((self.t, p.decode('latin-1')))


def replay(path, on_frame, t0=None, t1=None):
    """Calls on_frame(state) once a frame is complete (all its records applied)."""
    st = State()
    for typ, sub, rid, p in records(path):
        if typ == 4:
            if st.t is not None and (t0 is None or st.t >= t0) and on_frame(st) is False:
                return st
            if t1 is not None and st.t is not None and st.t > t1:
                return st
            st.t, st.step = struct.unpack_from('<dI', p, 0); st.key = sub
            st.events, st.cmds, st.drv = {}, {}, {}
            continue
        st.apply(typ, sub, rid, p)
        if typ == 10 and st.t is not None:
            on_frame(st); st.t = None
    if st.t is not None and (t0 is None or st.t >= t0):
        on_frame(st)
    return st


def load_layouts(st):
    files = [os.path.join(SRC, f) for f in ('ma2_bot_api.h', 'ma2_bot_track.h', 'ma2_bots_core.h', 'ma2_bot_ctrl.h', 'ma2_bot_surprise.h', 'ma2_bot_surprise_c.h', 'ma2_bot_brain.c')]
    L = Layouts([f for f in files if os.path.exists(f)])
    core = open(os.path.join(SRC, 'ma2_bots_core.c'), encoding='utf-8', errors='replace').read()
    m = re.search(r'typedef struct Bot \{.*?\} Bot;', core, re.S)
    if m:
        L.scan(strip_c(m.group(0)))
    for name, key in (('Ma2World', 'Ma2World'), ('Bot', 'Bot'), ('BotCtrl', 'BotCtrl'), ('Ma2Order', 'Ma2Order'), ('Ma2CtrlStatus', 'Ma2CtrlStatus'),
                      ('Ma2PlayerView', 'Ma2PlayerView'), ('Ma2Path', 'Ma2Path'), ('Ma2Brain', 'Ma2Brain')):
        want = st.info.get('sizeof.' + key)
        got = L.types.get(name)
        if want and (not got or got.size != int(want)):
            print('!! layout of %s: recording says %s bytes, these sources give %s -- fields may be off (use the sources of the recorded build)'
                  % (name, want, got.size if got else 'nothing'), file=sys.stderr)
    return L


def tnames(st):
    return {int(k.split('.')[1]): v.split(':')[0] for k, v in st.info.items() if k.startswith('table.')}


class Ctx:
    """What expressions see for one bot (or human) on the current frame."""
    def __init__(self, L, st, bot):
        self.L, self.st, self.bot = L, st, bot

    def env(self):
        L, st, i = self.L, self.st, self.bot
        e = {'t': st.t, 'bot': i, 'math': __import__('math')}
        wb = st.blobs.get((1, GLOBAL))
        w = View(L.types['Ma2World'], wb) if wb else None
        e['w'] = w
        bb = st.blobs.get((2, i))
        if bb is not None and 'Bot' in L.types:
            b = View(L.types['Bot'], bb); e['b'] = b; e['c'] = b.ctrl; e['o'] = b.order; e['s'] = b.status
        else:
            e['b'] = e['c'] = e['o'] = e['s'] = None
        brb = st.blobs.get((3, i))
        e['br'] = View(L.types['Ma2Brain'], brb) if brb is not None and 'Ma2Brain' in L.types else None
        e['v'] = None
        pl = st.addr.get((2, i)) or st.addr.get((7, i))
        if w and pl:
            for j in range(w.nplayers):
                if w.players[j].player == pl:
                    e['v'] = w.players[j]
        v = e['v']
        e['sp'] = (v.vel.x ** 2 + v.vel.z ** 2) ** 0.5 if v else None
        e['ev'] = {k: s for k, (c, s) in st.events.get(i, {}).items()}
        e['cmd'] = {k: d[1] for k, d in st.cmds.get(i, (0, {}))[1].items()}
        e['drv'] = st.drv.get(i, [])
        e['desc'] = st.desc.get(i, '')

        def g(kind, off, f='f'):
            buf = st.blobs.get((GKINDS[kind], i))
            if not buf or off + struct.calcsize(f) > len(buf):
                return None
            return struct.unpack_from('<' + f, buf, off)[0]
        e['g'] = g
        return e


# ---------------------------------------------------------------- commands
def enum_name(L, enum, v, prefix=''):
    n = L.enums.get(enum, {}).get(v)
    return (n[len(prefix):] if n and prefix and n.startswith(prefix) else n) or str(v)


def picture(L, st, only=None, full=False):
    wb = st.blobs.get((1, GLOBAL))
    if not wb:
        print('t=%.2f: no world yet' % st.t); return
    w = View(L.types['Ma2World'], wb)
    print('== t=%.3f step=%d  game_type=%d  players=%d  vehicles=%d  projectiles=%d  blasts=%d' % (st.t, st.step, w.game_type, w.nplayers, w.nvehicles, w.nproj, w.nblasts))
    for k in range(w.nobjectives):
        ob = w.objectives[k]
        print('   objective %d kind=%d nation=%d state=%d pos=%s carrier=%08X' % (k, ob.kind, ob.nation, ob.state, fmtv(ob.pos), ob.carrier))
    byp = {}
    for i in range(MAX_BOTS):
        a = st.addr.get((2, i))
        if a:
            byp[a] = i
    for j in range(w.nplayers):
        v = w.players[j]
        i = byp.get(v.player)
        if only is not None and i != only:
            continue
        kind = enum_name(L, 'Ma2ActorKind', v.kind, 'MA2_KIND_')
        sp = (v.vel.x ** 2 + v.vel.z ** 2) ** 0.5
        who = 'bot %-2d' % i if i is not None else ('HUMAN ' if v.is_human else 'other ')
        print('-- %s n%d %-11s %s pos=%s v=%.1f m/s vy=%.1f yaw=%.2f hp=%.0f/%.0f%s%s%s%s' % (
            who, v.nation, kind, '' if v.alive else 'DEAD', fmtv(v.pos), sp, v.vel.y, v.yaw, v.hp, v.hp_max,
            ' riding=%08X' % v.riding if v.riding else '', ' clamped=%08X' % v.clamped_to if v.clamped_to else '',
            ' rider=%08X' % v.enemy_rider if v.enemy_rider else '', ' firing' if v.firing else ''))
        if i is None:
            continue
        e = Ctx(L, st, i).env()
        b, c, o = e['b'], e['c'], e['o']
        if o is not None:
            print('   order %s pt=%s stop=%.0f tgt=%08X fire=%d hold=%d cargo=%d detach=%d jump=%d' % (
                enum_name(L, 'Ma2OrderType', o.type, 'MA2_ORD_'), fmtv(o.point), o.stop, o.target, o.fire, o.hold_fire, o.cargo, o.detach, o.jump))
            print('   ctrl mode=%d dest=%s tgt=%08X engaged=%d path=%d/%d branch=%s vt_alt=%.1f vt_mneed=%.1f lift=%.0f stalls=%d | status arrived=%d stalled=%d no_path=%d trapped=%d' % (
                c.mode, fmtv(c.dest), c.tgt, c.engaged, c.path.next, c.path.n, chr(c.va_branch) if c.va_branch else '-', c.vt_alt, c.vt_mneed, c.vt_lift_demand,
                c.stalls, e['s'].arrived, e['s'].stalled, e['s'].no_path, e['s'].trapped))
        cm = st.cmds.get(i)
        if cm:
            print('   cmds (%d steps): %s' % (cm[0], ' '.join('%d:%.2f[%.2f..%.2f]x%d' % (k, d[1], d[2], d[3], d[0]) for k, d in sorted(cm[1].items()))))
        if e['drv']:
            print('   drive: %s' % ', '.join(e['drv']))
        if e['desc']:
            print('   brain: %s' % e['desc'])
        evs = st.events.get(i, {})
        if evs:
            print('   events: %s' % ', '.join('%s=%g%s' % (k, round(s, 3), '(x%d)' % c if c > 1 else '') for k, (c, s) in sorted(evs.items())))
        if full:
            for nm, buf in (('bot', st.blobs.get((2, i))), ('brain', st.blobs.get((3, i)))):
                t = L.types.get('Bot' if nm == 'bot' else 'Ma2Brain')
                if buf is not None and t:
                    out = []; flatten(t, buf, 0, nm + '.', out)
                    for p, val in out:
                        print('     %s = %s' % (p, val))
    gl = st.events.get(GLOBAL)
    if gl:
        print('-- world events: %s' % ', '.join('%s=%g' % (k, round(s, 3)) for k, (c, s) in sorted(gl.items())))


def cmd_info(a):
    sizes, counts = {}, {}
    st = State(); frames = 0; t0 = t1 = None; matches = []
    for typ, sub, rid, p in records(a.rec):
        key = KINDS.get(sub, '?') if typ == 5 else {1: 'info', 2: 'str', 3: 'match', 4: 'frame', 6: 'events', 7: 'cmds', 8: 'drive', 9: 'text', 10: 'end', 11: 'note'}.get(typ, str(typ))
        sizes[key] = sizes.get(key, 0) + len(p) + 8; counts[key] = counts.get(key, 0) + 1
        if typ == 4:
            frames += 1; t = struct.unpack_from('<d', p, 0)[0]
            t0 = t if t0 is None else t0; t1 = t
        elif typ in (1, 3, 11):
            st.apply(typ, sub, rid, p)
            if typ == 3:
                matches.append(dict(st.match))
    print('file %s (%.1f MB on disk)' % (a.rec, os.path.getsize(a.rec) / 1048576))
    for k in ('built', 'exe', 'hz', 'algo'):
        print('  %s = %s' % (k, st.info.get(k)))
    for m in matches:
        print('  match t=%s game_type=%s nbots=%s nav=%s' % (m.get('t'), m.get('game_type'), m.get('nbots'), m.get('nav')))
    print('  frames %d, game time %s .. %s' % (frames, '%.1f' % t0 if t0 is not None else '-', '%.1f' % t1 if t1 is not None else '-'))
    tot = sum(sizes.values())
    for k, v in sorted(sizes.items(), key=lambda x: -x[1]):
        print('  %-8s %8.1f MB raw  %5.1f%%  (%d records)' % (k, v / 1048576, 100.0 * v / max(tot, 1), counts[k]))
    for t, n in st.notes:
        print('  note t=%s: %s' % (t, n))


def cmd_at(a):
    L = [None]

    def f(st):
        if st.t >= a.t:
            if L[0] is None:
                L[0] = load_layouts(st)
            picture(L[0], st, a.bot, a.full)
            return False
    replay(a.rec, f, t1=a.t + 1)


def cmd_series(a):
    exprs = [x.strip() for x in Layouts.split_decl(a.f)]   # commas inside calls / brackets stay
    L = [None]; nxt = [a.t0 or -1e9]
    print('t\t' + '\t'.join(exprs))

    def f(st):
        if L[0] is None:
            L[0] = load_layouts(st)
        if st.t < nxt[0]:
            return
        nxt[0] = st.t + (a.every or 0)
        e = Ctx(L[0], st, a.bot).env()
        vals = []
        for x in exprs:
            try:
                vals.append(fmtv(eval(x, {}, e)))
            except Exception as ex:
                vals.append('?' + type(ex).__name__)
        print('%.2f\t%s' % (st.t, '\t'.join(vals)))
    replay(a.rec, f, a.t0, a.t1)


def cmd_find(a):
    L = [None]; open_ = {}
    bots = [a.bot] if a.bot is not None else list(range(MAX_BOTS))

    def close(i, t):
        s, n = open_.pop(i)
        if t - s >= (a.min or 0):
            print('bot %d: %.2f .. %.2f (%.1f s, %d frames)' % (i, s, t, t - s, n))

    def f(st):
        if L[0] is None:
            L[0] = load_layouts(st)
        for i in bots:
            if (2, i) not in st.blobs:
                continue
            try:
                ok = bool(eval(a.expr, {}, Ctx(L[0], st, i).env()))
            except Exception:
                ok = False
            if ok:
                if i in open_:
                    open_[i] = (open_[i][0], open_[i][1] + 1)
                else:
                    open_[i] = (st.t, 1)
            elif i in open_:
                close(i, st.t)
        last[0] = st.t
    last = [0.0]
    replay(a.rec, f, a.t0, a.t1)
    for i in list(open_):
        close(i, last[0])


def cmd_diff(a):
    snaps = {}
    kind = {'bot': 2, 'brain': 3, 'world': 1, **GKINDS}[a.stream]
    sid = GLOBAL if a.stream == 'world' else a.bot
    L = [None]

    def f(st):
        if L[0] is None:
            L[0] = load_layouts(st)
        for tag, t in (('a', a.a), ('b', a.b)):
            if tag not in snaps and st.t >= t:
                buf = st.blobs.get((kind, sid))
                snaps[tag] = (st.t, bytes(buf) if buf else b'', st.addr.get((kind, sid)))
        if len(snaps) == 2:
            return False
    replay(a.rec, f, min(a.a, a.b) - 0.001)
    (ta, ba, aa), (tb, bb, ab) = snaps['a'], snaps['b']
    print('%s of %s: t=%.2f (at %08X) vs t=%.2f (at %08X)' % (a.stream, 'world' if sid == GLOBAL else 'bot %d' % sid, ta, aa or 0, tb, ab or 0))
    tn = {1: 'Ma2World', 2: 'Bot', 3: 'Ma2Brain'}.get(kind)
    if tn and tn in L[0].types:
        A, B = [], []
        flatten(L[0].types[tn], ba, 0, '', A, False); flatten(L[0].types[tn], bb, 0, '', B, False)
        da = dict(A)
        for p, v in B:
            if da.get(p) != v:
                print('  %-40s %s -> %s' % (p, da.get(p), v))
        return
    for off in range(0, min(len(ba), len(bb)) - 3, 4):
        x, y = ba[off:off + 4], bb[off:off + 4]
        if x != y:
            fx, fy = struct.unpack('<f', x)[0], struct.unpack('<f', y)[0]
            ix, iy = struct.unpack('<I', x)[0], struct.unpack('<I', y)[0]
            print('  +0x%03X  %08X -> %08X   f32 %s -> %s' % (off, ix, iy, fmtv(fx), fmtv(fy)))


def cmd_events(a):
    rx = re.compile(a.grep) if a.grep else None

    def f(st):
        for sid, d in st.events.items():
            if a.bot is not None and sid != a.bot:
                continue
            items = [(k, c, s) for k, (c, s) in d.items() if not rx or rx.search(k)]
            if items:
                who = 'bot %d' % sid if sid < MAX_BOTS else 'world'
                print('%.2f %s: %s' % (st.t, who, ', '.join('%s=%g%s' % (k, round(s, 3), '(x%d)' % c if c > 1 else '') for k, c, s in sorted(items))))
    replay(a.rec, f, a.t0, a.t1)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('info'); p.add_argument('rec'); p.set_defaults(fn=cmd_info)
    p = sp.add_parser('at'); p.add_argument('rec'); p.add_argument('t', type=float); p.add_argument('--bot', type=int); p.add_argument('--full', action='store_true'); p.set_defaults(fn=cmd_at)
    p = sp.add_parser('series'); p.add_argument('rec'); p.add_argument('--bot', type=int, required=True); p.add_argument('--f', required=True)
    p.add_argument('--t0', type=float); p.add_argument('--t1', type=float); p.add_argument('--every', type=float); p.set_defaults(fn=cmd_series)
    p = sp.add_parser('find'); p.add_argument('rec'); p.add_argument('--expr', required=True); p.add_argument('--bot', type=int)
    p.add_argument('--t0', type=float); p.add_argument('--t1', type=float); p.add_argument('--min', type=float, help='shortest span to show (s)'); p.set_defaults(fn=cmd_find)
    p = sp.add_parser('diff'); p.add_argument('rec'); p.add_argument('--bot', type=int, default=0); p.add_argument('--stream', required=True, choices=['bot', 'brain', 'world'] + list(GKINDS))
    p.add_argument('--a', type=float, required=True); p.add_argument('--b', type=float, required=True); p.set_defaults(fn=cmd_diff)
    p = sp.add_parser('events'); p.add_argument('rec'); p.add_argument('--bot', type=int); p.add_argument('--t0', type=float); p.add_argument('--t1', type=float)
    p.add_argument('--grep'); p.set_defaults(fn=cmd_events)
    a = ap.parse_args()
    a.fn(a)


if __name__ == '__main__':
    main()
