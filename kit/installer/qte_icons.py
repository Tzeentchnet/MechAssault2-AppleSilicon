"""The PC quick-time-event prompt sprites (interface/PC/QTE/*.tif in pc_assets/common.mgf, and their 2x/4x copies).

A QTE prompt shows the game's own button sprite. On PC the sprite shows the input the player has to
press, drawn in the style of that device:

  K_<glyph>_<state>.tif   keyboard keys: light-grey keycaps made from the game's trigger tab, dark legend
  M_<part>_<state>.tif    mouse buttons and wheel: the same keycap with a mouse, the used part in the game's orange
  K_idle.tif              the waiting keycap (the game's idle sprites carry no letter either)
  P_<role>_<state>.tif    PlayStation: dark buttons with the four shapes in their colours, L2/R2 on dark tabs

The Xbox sprites are the game's own and are not touched. The error state keeps the game's dark red for
every device. The sprites are made here, on your PC, from your disc's
interface/Sprites/UI_Navigation/buttons/*.tif: each 32x32 DXT5 sprite is decoded, its letter removed
(interior texels that differ from the button's face colour are painted over by interpolating the face
colour across each row), its face recoloured for the device (keeping the sprite's own shading, rim and
glow), and the glyph (qte_glyphs.py, our own drawings) is drawn into it with anti-aliasing. The result
is wrapped in the original MGIC header as uncompressed linear A8R8G8B8 (header flags 0x80000000).

Enhanced textures: the sprites never go through the AI upscaler. For each installed 2x/4x pack the
sprites are drawn again at that size (the glyph crisp at that size; the button body from the pack's own
upscaled sprite of the same button, so it matches the Xbox buttons in that pack, or the disc sprite
resampled when the pack has none) and written as an extra pack index, pc_assets/texture_packs/<n>x/,
which the game's texture pack loader reads beside the main pack (same keys: SHA-256 of the 1x pixels).

Nothing of the picture is stored in the project: data/qte-icons.json holds only file names and
SHA-256 values (of your disc's sprites, and of the 1x sprites this procedure makes from them), so a
damaged disc or a changed procedure is noticed. The 2x/4x copies depend on the pack, so they are not.

  icons(game_mgf) -> {path: bytes}                 (installer: the 1x sprites for pc_assets/common.mgf)
  write_packs(install, log)                        (installer: pc_assets/texture_packs/<n>x for each installed pack)
  glyph_list() -> text                             (pc_assets/qte-glyphs.txt: the keys the runtime may name)
  python qte_icons.py record <disc common.mgf>     (release tooling: re-record the SHA-256 values)
"""
import hashlib, json, struct
from collections import Counter
from pathlib import Path

import qte_glyphs as G

HERE = Path(__file__).resolve().parent
DATA = HERE / 'data'
ROLES = ['button_A', 'button_X', 'button_Y', 'button_B', 'trigger_L', 'trigger_R']
STATES = ['idle', 'active', 'pressed', 'error']
SOURCE = 'interface/Sprites/UI_Navigation/buttons/%s_%s.tif'
PREFIX = 'interface/PC/QTE/'
SIZE = 32
FACE_TOLERANCE = 28          # max channel difference from the face colour that still counts as face
SCALES = (2, 4)

# ---- device palettes (RGB) -------------------------------------------------------------------------
# both keycap states carry a near-black legend: the old pressed state (grey with a white legend) was hard to
# read on the HUD (1.2.3, player feedback)
KEY_FACE = {'idle': (222, 222, 222), 'active': (245, 245, 245), 'pressed': (200, 200, 200)}
KEY_INK = {'active': (10, 10, 10), 'pressed': (10, 10, 10)}
ACCENT = (242, 140, 30)                          # the game's own trigger orange
ERROR_INK = (238, 150, 160)                      # the game's error-state letter colour
PS_FACE = {'idle': (40, 40, 44), 'active': (40, 40, 44), 'pressed': (78, 78, 84)}
PS_SHAPE = {'button_A': 'cross', 'button_X': 'square', 'button_Y': 'triangle', 'button_B': 'circle', 'trigger_L': 'L2', 'trigger_R': 'R2'}
PS_COLOR = {'cross': (124, 178, 232), 'circle': (255, 102, 102), 'square': (255, 105, 248), 'triangle': (64, 226, 160),
            'L2': (235, 235, 235), 'R2': (235, 235, 235)}


def sha(data):
    return hashlib.sha256(data).hexdigest()


# ---- disc sprite decoding --------------------------------------------------------------------------
def _rgb565(c):
    r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
    return [(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)]


def decode_dxt5(data, width=SIZE, height=SIZE):
    """BGRA8 rows from DXT5 blocks (deterministic integer decode)."""
    out = bytearray(width * height * 4)
    blocks_x = width // 4
    for by in range(height // 4):
        for bx in range(blocks_x):
            block = data[(by * blocks_x + bx) * 16:(by * blocks_x + bx + 1) * 16]
            a0, a1 = block[0], block[1]
            if a0 > a1:
                alphas = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
            else:
                alphas = [a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
            alpha_bits = int.from_bytes(block[2:8], 'little')
            c0, c1 = struct.unpack_from('<HH', block, 8)
            p0, p1 = _rgb565(c0), _rgb565(c1)
            palette = [p0, p1, [(2 * a + b) // 3 for a, b in zip(p0, p1)], [(a + 2 * b) // 3 for a, b in zip(p0, p1)]]
            indices = struct.unpack_from('<I', block, 12)[0]
            for i in range(16):
                r, g, b = palette[(indices >> (2 * i)) & 3]
                o = ((by * 4 + i // 4) * width + bx * 4 + i % 4) * 4
                out[o:o + 4] = bytes((b, g, r, alphas[(alpha_bits >> (3 * i)) & 7]))
    return bytes(out)


def _rgba_from_bgra(bgra):
    px = bytearray(bgra)
    px[0::4], px[2::4] = bgra[2::4], bgra[0::4]
    return list(px)


def _bgra_bytes(rgba):
    px = bytearray(rgba)
    px[0::4], px[2::4] = bytes(rgba[2::4]), bytes(rgba[0::4])
    return bytes(px)


# ---- letter removal (any size) ---------------------------------------------------------------------
def blank(px, w, s=1):
    """Remove the letter from a button sprite (RGBA list, w x w); s = scale (1 for the disc's 32x32).
    A texel is interior when every texel within 2*s of it is opaque; interior texels whose colour differs
    from the face colour (most common colour of the interior) are the letter, grown by 2*s texels and
    painted over by interpolating between the nearest face texels left and right on the same row."""
    n = w * w
    solid = [1 if px[i * 4 + 3] >= 200 else 0 for i in range(n)]
    sat = [0] * ((w + 1) * (w + 1))                       # summed-area table of the opaque texels
    for y in range(w):
        run = 0
        for x in range(w):
            run += solid[y * w + x]
            sat[(y + 1) * (w + 1) + x + 1] = sat[y * (w + 1) + x + 1] + run
    rad = 2 * s; full = (2 * rad + 1) ** 2
    inner = bytearray(n)
    for y in range(rad, w - rad):
        for x in range(rad, w - rad):
            y0, y1, x0, x1 = y - rad, y + rad + 1, x - rad, x + rad + 1
            if sat[y1 * (w + 1) + x1] - sat[y0 * (w + 1) + x1] - sat[y1 * (w + 1) + x0] + sat[y0 * (w + 1) + x0] == full:
                inner[y * w + x] = 1
    out = list(px)
    idx = [i for i in range(n) if inner[i]]
    if idx:
        key = Counter((px[i * 4] >> 4, px[i * 4 + 1] >> 4, px[i * 4 + 2] >> 4) for i in idx).most_common(1)[0][0]
        face_px = [i for i in idx if (px[i * 4] >> 4, px[i * 4 + 1] >> 4, px[i * 4 + 2] >> 4) == key]
        face = [sum(px[i * 4 + k] for i in face_px) // len(face_px) for k in range(3)]
        grown = bytearray(n)
        for i in idx:
            if max(abs(px[i * 4 + k] - face[k]) for k in range(3)) > FACE_TOLERANCE:
                grown[i] = 1
        for _ in range(2 * s):           # DXT blocks smear the letter's colour a texel or two further
            nxt = bytearray(grown)
            for i in range(n):
                if grown[i]:
                    x, y = i % w, i // w
                    for dy in (-1, 0, 1):
                        for dx in (-1, 0, 1):
                            if 0 <= x + dx < w and 0 <= y + dy < w and inner[(y + dy) * w + x + dx]:
                                nxt[(y + dy) * w + x + dx] = 1
            grown = nxt
        for i in range(n):
            if not grown[i]:
                continue
            x, y = i % w, i // w
            left = next((xx for xx in range(x - 1, -1, -1) if inner[y * w + xx] and not grown[y * w + xx]), None)
            right = next((xx for xx in range(x + 1, w) if inner[y * w + xx] and not grown[y * w + xx]), None)
            if left is not None and right is not None:
                t = (x - left) / (right - left)
                a, b = (y * w + left) * 4, (y * w + right) * 4
                for k in range(3):
                    out[i * 4 + k] = int(px[a + k] * (1 - t) + px[b + k] * t + 0.5)
            else:
                out[i * 4:i * 4 + 3] = face
    for i in range(n):                    # fully transparent texels carry no colour (no fringes when filtered)
        if out[i * 4 + 3] == 0:
            out[i * 4] = out[i * 4 + 1] = out[i * 4 + 2] = 0
    return out


def recolor(px, w, face):
    """Opaque texels take the new face colour, keeping the sprite's own shading (luminance relative to the
    median of the body, at most 1.6x): the rim stays light, the glow outside the body is untouched."""
    n = w * w
    body = [i for i in range(n) if px[i * 4 + 3] >= 200]
    if not body:
        return list(px)

    def lum(i):
        return 30 * px[i * 4] + 59 * px[i * 4 + 1] + 11 * px[i * 4 + 2] + 100
    ref = sorted(lum(i) for i in body)[len(body) // 2]
    out = list(px)
    for i in body:
        k = min(1.6, lum(i) / ref)
        for c in range(3):
            out[i * 4 + c] = min(255, int(face[c] * k))
    return out


def stamp(px, cover, color):
    """Draw colour over the sprite with a coverage mask (straight alpha, 'over')."""
    out = list(px)
    for i, a in enumerate(cover):
        if a <= 0:
            continue
        o = i * 4; da = out[o + 3] / 255.0
        oa = a + da * (1 - a)
        for c in range(3):
            out[o + c] = int((color[c] * a + out[o + c] * da * (1 - a)) / oa + 0.5)
        out[o + 3] = int(oa * 255 + 0.5)
    return out


def upsample(px, w, s):
    """Bilinear resample of a w x w RGBA sprite to (w*s) x (w*s) (premultiplied, so no dark fringes)."""
    m = w * s; out = [0] * (m * m * 4)
    pre = []
    for i in range(w * w):
        a = px[i * 4 + 3]
        pre.append((px[i * 4] * a, px[i * 4 + 1] * a, px[i * 4 + 2] * a, a))
    for y in range(m):
        fy = (y + 0.5) / s - 0.5; y0 = int(fy // 1); ty = fy - y0
        ya, yb = min(max(y0, 0), w - 1), min(max(y0 + 1, 0), w - 1)
        for x in range(m):
            fx = (x + 0.5) / s - 0.5; x0 = int(fx // 1); tx = fx - x0
            xa, xb = min(max(x0, 0), w - 1), min(max(x0 + 1, 0), w - 1)
            p = [0.0] * 4
            for (yy, wy) in ((ya, 1 - ty), (yb, ty)):
                for (xx, wx) in ((xa, 1 - tx), (xb, tx)):
                    q = pre[yy * w + xx]; f = wy * wx
                    for c in range(4):
                        p[c] += q[c] * f
            o = (y * m + x) * 4
            a = p[3]
            if a > 0:
                out[o:o + 3] = [min(255, int(p[c] / a + 0.5)) for c in range(3)]
            out[o + 3] = min(255, int(a + 0.5))
    return out


# ---- the sprite set ------------------------------------------------------------------------------
def _ink_colour(state):
    return ERROR_INK if state == 'error' else KEY_INK[state]


def sprite_list():
    """[(name, source role, state, kind, spec)] for every sprite of the PC set."""
    out = [('K_idle', 'trigger_L', 'idle', 'key', None), ]
    for gid, spec in sorted(G.key_glyphs().items()):
        for st in ('active', 'pressed', 'error'):
            out.append(('K_%s_%s' % (gid, st), 'trigger_L', st, 'key', spec))
    for part, spec in sorted(G.mouse_glyphs().items()):
        for st in ('active', 'pressed', 'error'):
            out.append(('M_%s_%s' % (part, st), 'trigger_L', st, 'key', spec))
    for role in ROLES:
        for st in STATES:
            out.append(('P_%s_%s' % (role, st), role, st, 'ps', None if st == 'idle' else ('ps', PS_SHAPE[role])))
    return out


class Bodies:
    """Letterless button bodies per (role, state) at one size: from the disc (1x), from the enhanced pack's
    upscaled copy (2x/4x) or the disc sprite resampled; recoloured per device on demand (cached)."""

    def __init__(self, disc, scale, pack=None):
        self.disc, self.scale, self.pack = disc, scale, pack or {}
        self.cache = {}; self.used_pack = 0

    def plain(self, role, state):
        key = (role, state)
        if key not in self.cache:
            original = self.disc[(role, state)]
            px = _rgba_from_bgra(decode_dxt5(original[149:149 + 1024]))
            s = self.scale
            if s == 1:
                self.cache[key] = blank(px, SIZE, 1)
            else:
                up = self.pack.get(_fingerprint(px, SIZE))
                if up is not None and up[0] == SIZE * s:
                    self.used_pack += 1
                    self.cache[key] = blank(list(up[1]), SIZE * s, s)
                else:
                    self.cache[key] = upsample(blank(px, SIZE, 1), SIZE, s)
        return self.cache[key]

    def styled(self, role, state, kind):
        key = (role, state, kind)
        if key not in self.cache:
            px = self.plain(role, state); w = SIZE * self.scale
            if state == 'error':
                self.cache[key] = px
            else:
                self.cache[key] = recolor(px, w, (KEY_FACE if kind == 'key' else PS_FACE)[state])
        return self.cache[key]


def zoom(bodies, role, state):
    """How much smaller this state's body is than the active one (error and idle sprites are smaller)."""
    def width(st):
        px = bodies.plain(role, st); w = SIZE * bodies.scale
        xs = [i % w for i in range(w * w) if px[i * 4 + 3] >= 200]
        return (max(xs) - min(xs) + 1) if xs else w
    key = ('zoom', role, state)
    if key not in bodies.cache:
        bodies.cache[key] = 1.0 if state in ('active', 'pressed') else min(1.0, round(width(state) / width('active'), 2))
    return bodies.cache[key]


def render(bodies, row, masks=None):
    """RGBA list of one sprite at the bodies' size. masks: optional cache {(spec, size): mask}."""
    name, role, state, kind, spec = row
    size = SIZE * bodies.scale
    px = bodies.styled(role, state, kind)
    if spec is None:
        return list(px)
    z = zoom(bodies, role, state)
    m = None
    if masks is not None:
        m = masks.get((spec, size, z))
    if m is None:
        m = G.mask(spec, size, z)
        if masks is not None:
            masks[(spec, size, z)] = m
    if kind == 'key':
        out = stamp(px, m['ink'], _ink_colour(state))
        if m['accent']:
            out = stamp(out, m['accent'], ERROR_INK if state == 'error' else ACCENT)
        return out
    shape = PS_SHAPE[role]
    if state == 'error':
        col = ERROR_INK
    elif state == 'pressed':
        col = tuple(min(255, int(v * 1.15) + 30) for v in PS_COLOR[shape])
    else:
        col = PS_COLOR[shape]
    return stamp(px, m['ink'], col)


def _fingerprint(rgba, w):
    """The texture pack key of a 2D texture: SHA-256 over (1, w, h, 1, 1) and its RGBA rows
    (nv2a_texture_pack.cpp pack_fingerprint)."""
    return hashlib.sha256(struct.pack('<5I', 1, w, w, 1, 1) + bytes(rgba)).hexdigest()


def wrap(original, payload):
    """The original sprite's MGIC header, re-labelled for uncompressed linear BGRA pixels."""
    if len(original) != 1173 or original[4:8] != b'MGIc':
        raise ValueError('unexpected original button sprite container')
    blob = bytearray(original[:149]); blob.extend(payload)
    struct.pack_into('<I', blob, 8, len(blob)); struct.pack_into('<I', blob, 40, len(blob) - 32)
    for key, value in ((b'flgs', 0x80000000), (b'size', len(payload))):
        pos = blob.find(key, 32, 149)
        if pos < 0: raise ValueError('missing MGIC attribute')
        struct.pack_into('<I', blob, pos + 8, value)
    bits = blob.find(b'bits', 32, 149)
    if bits < 0: raise ValueError('missing MGIC bits attribute')
    struct.pack_into('<I', blob, bits + 4, len(payload) + 8)
    return bytes(blob)


def disc_sprites(game_mgf):
    return {(role, st): game_mgf.file(SOURCE % (role, st)) for role in ROLES for st in STATES}


def build(disc, scale=1, pack=None, masks=None):
    """{sprite name: RGBA list} at one scale. disc: {(role, state): original sprite bytes}."""
    bodies = Bodies(disc, scale, pack)
    out = {row[0]: render(bodies, row, masks) for row in sprite_list()}
    return out, bodies


def icons(game_mgf):
    """{overlay path: sprite bytes} from the disc's common.mgf (an inspect_mgf.Mgf), checked against the release."""
    table = json.loads((DATA / 'qte-icons.json').read_text(encoding='utf-8'))
    disc = disc_sprites(game_mgf)
    for (role, st), original in disc.items():
        if sha(original) != table['sources'].get(SOURCE % (role, st)):
            raise SystemExit('The disc\'s %s is not the one this release was made from.' % (SOURCE % (role, st)))
    sprites, _ = build(disc)
    out = {}
    rows = {r[0]: r for r in sprite_list()}
    for name, px in sprites.items():
        path = PREFIX + name + '.tif'
        blob = wrap(disc[(rows[name][1], rows[name][2])], _bgra_bytes(px))
        if table['icons'].get(path) != sha(blob):
            raise SystemExit('QTE icon %s did not come out as expected.' % path)
        out[path] = blob
    if len(out) != len(table['icons']):
        raise SystemExit('The QTE icon set does not match the release (%d icons, %d expected).' % (len(out), len(table['icons'])))
    return out


def glyph_list():
    """pc_assets/qte-glyphs.txt: one glyph id per line (keys, then mouse parts), for the runtime."""
    keys = sorted(G.key_glyphs()); mouse = sorted(G.mouse_glyphs())
    return '# MechAssault 2 PC QTE sprites: K_<id>_<state>.tif and M_<id>_<state>.tif in interface/PC/QTE\n' + \
        ''.join('K %s\n' % k for k in keys) + ''.join('M %s\n' % m for m in mouse)


# ---- 2x/4x: extra texture pack index beside the enhanced pack --------------------------------------
def _dds(rgba, w):
    """Uncompressed B8G8R8A8 DDS with a full mip chain (box filtered, premultiplied)."""
    levels = [list(rgba)]
    size = w
    while size > 1:
        src = levels[-1]; half = size // 2; dst = [0] * (half * half * 4)
        for y in range(half):
            for x in range(half):
                acc = [0, 0, 0, 0]
                for dy in (0, 1):
                    for dx in (0, 1):
                        o = ((2 * y + dy) * size + 2 * x + dx) * 4; a = src[o + 3]
                        acc[0] += src[o] * a; acc[1] += src[o + 1] * a; acc[2] += src[o + 2] * a; acc[3] += a
                o = (y * half + x) * 4
                if acc[3]:
                    dst[o:o + 3] = [(acc[c] + acc[3] // 2) // acc[3] for c in range(3)]
                dst[o + 3] = (acc[3] + 2) // 4
        levels.append(dst); size = half
    header = struct.pack('<4sI6I44x', b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000, w, w, w * 4, 0, len(levels))
    pf = struct.pack('<II4sIIIII', 32, 0x41, b'\0\0\0\0', 32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
    caps = struct.pack('<5I', 0x1000 | 0x400000 | 0x8, 0, 0, 0, 0)
    return header + pf + caps + b''.join(_bgra_bytes(lv) for lv in levels), len(levels)


def _pack_bodies(pack_dir, disc, log):
    """{fingerprint: (size, RGBA)} of the disc's button sprites in an installed enhanced pack (top mip)."""
    import qte_bc7
    out = {}
    index = pack_dir / 'index.json'
    if not index.is_file():
        return out
    try:
        resources = json.loads(index.read_text(encoding='utf-8')).get('resources', {})
    except (OSError, ValueError):
        return out
    wanted = {}
    for original in disc.values():
        px = _rgba_from_bgra(decode_dxt5(original[149:149 + 1024]))
        wanted[_fingerprint(px, SIZE)] = True
    for res in resources.values():
        key = res.get('original_rgba_match_key')
        if key not in wanted or key in out:
            continue
        try:
            blob = (pack_dir / res['dds_file']).read_bytes()
            w, h, rgba = qte_bc7.read_dds_rgba(blob)
            if w == h and w % SIZE == 0:
                out[key] = (w, rgba)
        except (OSError, ValueError, KeyError) as e:
            log('  (QTE sprites: %s from the pack could not be read: %s)' % (res.get('name'), e))
    return out


def write_pack(install, scale, disc=None, log=print, masks=None):
    """pc_assets/texture_packs/<scale>x/: the PC QTE sprites drawn at that size, keyed by their 1x pixels."""
    install = Path(install)
    if disc is None:
        import sys
        sys.path.insert(0, str(HERE))
        from inspect_mgf import Mgf
        disc = disc_sprites(Mgf(install / 'game_files' / 'common.mgf'))
    target = install / 'pc_assets' / 'texture_packs' / ('%dx' % scale)
    pack = _pack_bodies(install / 'game_files' / 'texture_packs' / ('%dx' % scale), disc, log)
    small, _ = build(disc, 1, masks=masks)
    big, bodies = build(disc, scale, pack, masks)
    import shutil
    if target.exists():
        shutil.rmtree(target)
    (target / 'textures').mkdir(parents=True)
    resources = {}
    for name in sorted(big):
        blob, mips = _dds(big[name], SIZE * scale)
        digest = sha(blob)
        (target / 'textures' / (digest + '.dds')).write_bytes(blob)
        resources[digest] = {'name': PREFIX + name + '.tif', 'kind': '2d', 'original_width': SIZE, 'original_height': SIZE,
                             'original_depth': 1, 'frames': 1, 'original_rgba_match_key': _fingerprint(small[name], SIZE),
                             'dds_file': 'textures/%s.dds' % digest, 'dds_format': 'B8G8R8A8_UNORM', 'dds_sha256': digest,
                             'width': SIZE * scale, 'height': SIZE * scale, 'depth': 1, 'mip_levels': mips}
    (target / 'index.json').write_text(json.dumps({'schema': 1, 'scale': scale, 'pc_qte': 1, 'resources': resources},
                                                  indent=0, sort_keys=True) + '\n', encoding='utf-8')
    log('QTE sprites at %dx: %d (button bodies from the %dx pack: %d of %d)' % (scale, len(resources), scale, bodies.used_pack,
                                                                                 len([k for k in bodies.cache if len(k) == 2 and k[0] != 'zoom'])))


def write_packs(install, log=print):
    """Draw the 2x/4x sprites for every enhanced pack that is installed (and remove stale ones)."""
    install = Path(install)
    masks = {}
    for scale in SCALES:
        if (install / 'game_files' / 'texture_packs' / ('%dx' % scale) / 'index.json').is_file():
            write_pack(install, scale, log=log, masks=masks)
        else:
            stale = install / 'pc_assets' / 'texture_packs' / ('%dx' % scale)
            if stale.exists():
                import shutil
                shutil.rmtree(stale)


def record(game_common):
    """Release tooling: record source and result SHA-256 values (and update pc-overlay.json)."""
    import sys
    sys.path.insert(0, str(HERE))
    from inspect_mgf import Mgf
    game = Mgf(game_common)
    disc = disc_sprites(game)
    sprites, _ = build(disc)
    rows = {r[0]: r for r in sprite_list()}
    icons_ = {PREFIX + name + '.tif': sha(wrap(disc[(rows[name][1], rows[name][2])], _bgra_bytes(px))) for name, px in sprites.items()}
    table = {'sources': {SOURCE % k: sha(v) for k, v in sorted(disc.items())}, 'icons': dict(sorted(icons_.items()))}
    (DATA / 'qte-icons.json').write_text(json.dumps(table, indent=1) + '\n', encoding='utf-8')
    overlay = DATA / 'pc-overlay.json'
    if overlay.is_file():
        spec = json.loads(overlay.read_text(encoding='utf-8'))
        old = [p for p in spec['changed'] if p.lower().startswith(PREFIX.lower())]
        for p in old:
            del spec['changed'][p]
        spec['changed'].update(icons_)
        spec['files'] += len(icons_) - len(old)
        overlay.write_text(json.dumps(spec, indent=1, sort_keys=True) + '\n', encoding='utf-8')
    print('recorded', len(icons_), 'icons')


if __name__ == '__main__':
    import sys
    if len(sys.argv) == 3 and sys.argv[1] == 'record': record(sys.argv[2])
    else: sys.exit(__doc__)
