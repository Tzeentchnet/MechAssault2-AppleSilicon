"""The glyphs drawn on the PC quick-time-event button sprites (qte_icons.py): one table, our own drawings.

Every key, mouse input and PlayStation symbol is described here as simple geometry (stroked centre
lines with round ends, filled polygons and rounded rectangles) and rasterised with anti-aliasing at
the sprite's size (32, 64 or 128 pixels). No font file is used, so the result is the same on every PC
(arc points are rounded to 1/256 unit, so the pictures do not depend on the C library's sin/cos).

  key_glyphs()            {glyph id: label spec}   every key a binding can name (see GLYPH_IDS for the runtime list)
  mask(spec, size)        {'ink': coverage, 'accent': coverage}  coverage = list of floats 0..1, size*size, row-major
"""
import math

# ---- geometry helpers (font units: capitals from y=0 to the baseline y=10, centre lines) -------------
Q = 256.0


def _q(v):
    return round(v * Q) / Q


def arc(cx, cy, rx, ry, a0, a1, n=None):
    """Points on an elliptical arc from angle a0 to a1 (degrees, y down: -90 is the top)."""
    if n is None:
        n = max(6, int(abs(a1 - a0) / 9))
    out = []
    for i in range(n + 1):
        a = math.radians(a0 + (a1 - a0) * i / n)
        out.append((_q(cx + rx * math.cos(a)), _q(cy + ry * math.sin(a))))
    return out


def bez(p0, p1, p2, p3, n=14):
    out = []
    for i in range(n + 1):
        t = i / n; u = 1 - t
        out.append((_q(u * u * u * p0[0] + 3 * u * u * t * p1[0] + 3 * u * t * t * p2[0] + t * t * t * p3[0]),
                    _q(u * u * u * p0[1] + 3 * u * u * t * p1[1] + 3 * u * t * t * p2[1] + t * t * t * p3[1])))
    return out


def ring(cx, cy, rx, ry):
    return arc(cx, cy, rx, ry, 0, 360, 40)


def dot(x, y):
    return [(x, y), (x, y)]


def shift(paths, dx=0.0, dy=0.0, sx=1.0, sy=1.0):
    return [[(_q(x * sx + dx), _q(y * sy + dy)) for x, y in p] for p in paths]


# ---- the stroke font -------------------------------------------------------------------------------
# glyph: (advance width, [polylines]); the advance is the centre-line width (ink adds the stroke).
_S_TOP = arc(3, 2.6, 2.75, 2.6, -25, -270)
_S_BOTTOM = arc(3, 7.6, 3, 2.4, -90, 155)
_S = _S_TOP + _S_BOTTOM[1:]
_s_small = shift([_S], 0, 3.5, 0.92, 0.65)[0]


def _P_bowl():
    return [(0, 0), (3.4, 0)] + arc(3.4, 2.8, 2.8, 2.8, -90, 90)[1:] + [(0, 5.6)]


GLYPHS = {
    'A': (6.6, [[(0, 10), (3.3, 0), (6.6, 10)], [(1.25, 6.6), (5.35, 6.6)]]),
    'B': (6.2, [[(0, 5), (3.6, 5)] + arc(3.6, 7.5, 2.6, 2.5, -90, 90)[1:] + [(0, 10), (0, 0), (3.3, 0)] + arc(3.3, 2.5, 2.4, 2.5, -90, 90)[1:]]),
    'C': (6.4, [arc(3.6, 5, 3.6, 5, -42, -318)]),
    'D': (6.4, [[(0, 0), (2.2, 0)] + arc(2.2, 5, 4.2, 5, -90, 90)[1:] + [(0, 10), (0, 0)]]),
    'E': (5.6, [[(5.6, 0), (0, 0), (0, 10), (5.6, 10)], [(0, 5), (4.9, 5)]]),
    'F': (5.4, [[(5.4, 0), (0, 0), (0, 10)], [(0, 5), (4.7, 5)]]),
    'G': (6.6, [arc(3.6, 5, 3.6, 5, -42, -360) + [(7.2, 10)], [(4.2, 5.4), (7.2, 5.4)]]),
    'H': (6.2, [[(0, 0), (0, 10)], [(6.2, 0), (6.2, 10)], [(0, 5), (6.2, 5)]]),
    'I': (2.8, [[(1.4, 0), (1.4, 10)], [(0, 0), (2.8, 0)], [(0, 10), (2.8, 10)]]),
    'J': (5.2, [[(5.2, 0), (5.2, 7.4)] + arc(2.6, 7.4, 2.6, 2.6, 0, 165)[1:]]),
    'K': (6.2, [[(0, 0), (0, 10)], [(6.0, 0), (0, 6.2)], [(2.2, 4.0), (6.2, 10)]]),
    'L': (5.4, [[(0, 0), (0, 10), (5.4, 10)]]),
    'M': (7.6, [[(0, 10), (0, 0), (3.8, 7.6), (7.6, 0), (7.6, 10)]]),
    'N': (6.2, [[(0, 10), (0, 0), (6.2, 10), (6.2, 0)]]),
    'O': (7.0, [ring(3.5, 5, 3.5, 5)]),
    'P': (6.0, [[(0, 10)] + _P_bowl()]),
    'Q': (7.0, [ring(3.5, 5, 3.5, 5), [(4.3, 7.1), (7.2, 10.4)]]),
    'R': (6.2, [[(0, 10)] + _P_bowl(), [(3.0, 5.6), (6.2, 10)]]),
    'S': (5.8, [_S]),
    'T': (6.4, [[(0, 0), (6.4, 0)], [(3.2, 0), (3.2, 10)]]),
    'U': (6.2, [[(0, 0), (0, 6.6)] + arc(3.1, 6.6, 3.1, 3.4, 180, 0)[1:] + [(6.2, 0)]]),
    'V': (6.8, [[(0, 0), (3.4, 10), (6.8, 0)]]),
    'W': (9.0, [[(0, 0), (2.1, 10), (4.5, 1.6), (6.9, 10), (9.0, 0)]]),
    'X': (6.4, [[(0, 0), (6.4, 10)], [(6.4, 0), (0, 10)]]),
    'Y': (6.6, [[(0, 0), (3.3, 5.2), (6.6, 0)], [(3.3, 5.2), (3.3, 10)]]),
    'Z': (6.0, [[(0, 0), (6.0, 0), (0, 10), (6.0, 10)]]),
    '0': (5.8, [ring(2.9, 5, 2.9, 5)]),
    '1': (4.0, [[(0.6, 2.2), (3.2, 0), (3.2, 10)]]),
    '2': (5.8, [arc(2.9, 3.0, 2.9, 3.0, -168, 28) + [(0, 10), (5.9, 10)]]),
    '3': (5.8, [arc(2.8, 2.6, 2.7, 2.6, -158, 90) + arc(2.9, 7.55, 3.0, 2.45, -90, 160)[1:]]),
    '4': (6.0, [[(4.6, 10), (4.6, 0), (0, 7.0), (6.2, 7.0)]]),
    '5': (5.8, [[(5.4, 0), (0.9, 0), (0.5, 4.9)] + arc(2.9, 7.0, 3.0, 3.0, -128, 152)[1:]]),
    '6': (5.9, [ring(3.0, 6.95, 2.95, 3.05), bez((5.4, 0.8), (4.4, -0.3), (0.1, -0.5), (0.05, 6.6))]),
    '7': (5.8, [[(0, 0), (5.8, 0), (1.9, 10)]]),
    '8': (5.9, [ring(2.95, 2.55, 2.55, 2.55), ring(2.95, 7.45, 2.95, 2.55)]),
    '9': (5.9, [ring(2.9, 3.05, 2.95, 3.05), bez((5.85, 3.4), (5.8, 10.5), (1.6, 10.3), (0.5, 9.1))]),
    # lower case (x-height 3.5..10, descenders to 13)
    'a': (5.4, [ring(2.7, 6.75, 2.7, 3.25), [(5.4, 3.5), (5.4, 10)]]),
    'b': (5.6, [[(0, 0), (0, 10)], ring(2.85, 6.75, 2.85, 3.25)]),
    'c': (5.2, [arc(2.9, 6.75, 2.9, 3.25, -42, -318)]),
    'd': (5.6, [[(5.6, 0), (5.6, 10)], ring(2.75, 6.75, 2.85, 3.25)]),
    'e': (5.6, [[(0.1, 6.9), (5.6, 6.9)] + arc(2.85, 6.75, 2.85, 3.25, -3, -318)[1:]]),
    'g': (5.4, [ring(2.7, 6.6, 2.7, 3.1), [(5.4, 3.5), (5.4, 10.8)] + arc(2.8, 10.8, 2.6, 2.1, 0, 160)[1:]]),
    'h': (5.2, [[(0, 0), (0, 10)], [(0, 6.2)] + arc(2.6, 6.2, 2.6, 2.6, 180, 360)[1:] + [(5.2, 10)]]),
    'i': (0.0, [[(0, 3.5), (0, 10)], dot(0, 0.7)]),
    'k': (4.8, [[(0, 0), (0, 10)], [(4.6, 3.5), (0, 7.4)], [(1.5, 6.1), (4.8, 10)]]),
    'l': (0.0, [[(0, 0), (0, 10)]]),
    'm': (8.4, [[(0, 3.5), (0, 10)], [(0, 6)] + arc(2.1, 6.0, 2.1, 2.4, 180, 360)[1:] + [(4.2, 10)],
                [(4.2, 6)] + arc(6.3, 6.0, 2.1, 2.4, 180, 360)[1:] + [(8.4, 10)]]),
    'n': (5.2, [[(0, 3.5), (0, 10)], [(0, 6.2)] + arc(2.6, 6.2, 2.6, 2.6, 180, 360)[1:] + [(5.2, 10)]]),
    'o': (5.8, [ring(2.9, 6.75, 2.9, 3.25)]),
    'p': (5.6, [[(0, 3.5), (0, 13)], ring(2.85, 6.75, 2.85, 3.25)]),
    'r': (3.8, [[(0, 3.5), (0, 10)], [(0, 6.6)] + arc(3.4, 6.9, 3.4, 3.3, 180, 285)[1:]]),
    's': (5.0, [_s_small]),
    't': (3.8, [[(1.3, 1.2), (1.3, 8.6)] + arc(3.1, 8.6, 1.8, 1.4, 180, 90)[1:] + [(3.9, 10)], [(0, 3.6), (3.6, 3.6)]]),
    'u': (5.2, [[(0, 3.5), (0, 7.3)] + arc(2.6, 7.3, 2.6, 2.7, 180, 0)[1:], [(5.2, 3.5), (5.2, 10)]]),
    'r_': (0, []),
    # punctuation and symbols
    '.': (0.0, [dot(0, 9.4)]),
    ',': (1.2, [[(1.0, 9.0), (1.0, 9.6), (0.0, 11.6)]]),
    ';': (1.2, [dot(1.0, 4.2), [(1.0, 9.0), (1.0, 9.6), (0.0, 11.6)]]),
    ':': (0.0, [dot(0, 4.2), dot(0, 9.4)]),
    '/': (4.4, [[(4.4, -0.4), (0, 10.4)]]),
    '\\': (4.4, [[(0, -0.4), (4.4, 10.4)]]),
    '`': (1.8, [[(0, 0), (1.8, 2.2)]]),
    "'": (0.0, [[(0, 0), (0, 3.4)]]),
    '"': (2.6, [[(0, 0), (0, 3.4)], [(2.6, 0), (2.6, 3.4)]]),
    '[': (2.8, [[(2.8, -0.6), (0, -0.6), (0, 10.6), (2.8, 10.6)]]),
    ']': (2.8, [[(0, -0.6), (2.8, -0.6), (2.8, 10.6), (0, 10.6)]]),
    '(': (2.8, [arc(5.6, 5, 5.6, 6.2, -122, -238)]),
    ')': (2.8, [arc(-2.8, 5, 5.6, 6.2, -58, 58)]),
    '-': (4.2, [[(0, 6.0), (4.2, 6.0)]]),
    '=': (6.0, [[(0, 3.9), (6.0, 3.9)], [(0, 7.7), (6.0, 7.7)]]),
    '+': (6.0, [[(0, 5.8), (6.0, 5.8)], [(3.0, 2.8), (3.0, 8.8)]]),
    '*': (5.2, [[(2.6, 0.6), (2.6, 6.4)], [(0.1, 2.05), (5.1, 4.95)], [(0.1, 4.95), (5.1, 2.05)]]),
    '<': (5.8, [[(5.8, 1.8), (0, 5.8), (5.8, 9.8)]]),
    '>': (5.8, [[(0, 1.8), (5.8, 5.8), (0, 9.8)]]),
    '#': (6.6, [[(2.6, 0), (1.6, 10)], [(5.4, 0), (4.4, 10)], [(0.4, 3.4), (6.6, 3.4)], [(0, 6.8), (6.2, 6.8)]]),
    '$': (5.8, [_S, [(3.0, -1.4), (3.0, 11.4)]]),
    '!': (0.0, [[(0, 0), (0, 6.4)], dot(0, 9.4)]),
    '?': (5.2, [arc(2.6, 2.7, 2.6, 2.7, -170, 70)[:-1] + [(2.6, 6.6)], dot(2.6, 9.4)]),
    '^': (5.4, [[(0, 4.2), (2.7, 0), (5.4, 4.2)]]),
    '~': (6.2, [bez((0, 5.8), (1.6, 3.0), (4.6, 8.4), (6.2, 5.2))]),
    '&': (6.6, [bez((6.4, 10), (3.0, 6.4), (1.2, 4.2), (1.6, 2.2)) + arc(3.1, 2.3, 1.5, 1.9, 180, 360)[1:] +
                bez((4.6, 2.3), (4.6, 4.2), (0.0, 5.4), (0.0, 7.6))[1:] + bez((0.0, 7.6), (0.0, 10.8), (4.4, 10.8), (6.4, 6.2))[1:]]),
    '%': (7.4, [ring(1.6, 2.2, 1.6, 2.2), ring(5.8, 7.8, 1.6, 2.2), [(6.4, 0), (1.0, 10)]]),
    '@': (9.0, [arc(4.5, 5.2, 4.5, 5.2, 30, 340), ring(4.3, 5.6, 1.9, 2.2), [(6.2, 3.4), (6.2, 7.2)] + arc(7.2, 7.2, 1.0, 1.0, 180, 60)[1:]]),
    '_': (6.0, [[(0, 11.4), (6.0, 11.4)]]),
    '|': (0.0, [[(0, -0.6), (0, 10.6)]]),
    '{': (3.2, [bez((3.2, -0.6), (0.6, -0.6), (2.2, 5.0), (0, 5.0)) + bez((0, 5.0), (2.2, 5.0), (0.6, 10.6), (3.2, 10.6))[1:]]),
    '}': (3.2, [bez((0, -0.6), (2.6, -0.6), (1.0, 5.0), (3.2, 5.0)) + bez((3.2, 5.0), (1.0, 5.0), (2.6, 10.6), (0, 10.6))[1:]]),
    '²': (3.4, shift([arc(2.9, 3.0, 2.9, 3.0, -168, 28) + [(0, 10), (5.9, 10)]], 0, -0.4, 0.58, 0.5)),     # superscript two
    '³': (3.4, shift([arc(2.8, 2.6, 2.7, 2.6, -158, 90) + arc(2.9, 7.55, 3.0, 2.45, -90, 160)[1:]], 0, -0.4, 0.58, 0.5)),
    '°': (3.6, [ring(1.8, 2.0, 1.8, 2.0)]),                                      # degree
    '´': (1.8, [[(1.8, 0), (0, 2.2)]]),                                          # acute accent
    '¨': (3.2, [dot(0, 1.2), dot(3.2, 1.2)]),                                    # diaeresis
    '§': (5.0, [shift([_S], 0, -0.6, 0.86, 0.62)[0], shift([_S], 0, 4.4, 0.86, 0.62)[0]]),   # section sign
    'µ': (5.2, [[(0, 3.5), (0, 13)], [(0, 7.3)] + arc(2.6, 7.3, 2.6, 2.7, 180, 0)[1:], [(5.2, 3.5), (5.2, 10)]]),  # micro
    '£': (6.0, [arc(4.4, 2.6, 2.2, 2.6, -10, -180) + [(2.2, 8.2), (0.4, 10), (6.0, 10)], [(0, 5.4), (4.2, 5.4)]]),  # pound
    '¤': (6.0, [ring(3.0, 5.4, 2.4, 2.4), [(0, 2.4), (1.2, 3.6)], [(6.0, 2.4), (4.8, 3.6)], [(0, 8.4), (1.2, 7.2)], [(6.0, 8.4), (4.8, 7.2)]]),  # currency
    'ß': (5.8, [[(0, 10), (0, 2.8)] + arc(2.6, 2.8, 2.6, 2.8, 180, 360)[1:] + arc(2.8, 3.0, 2.4, 2.2, 0, 90)[1:] +
                     arc(2.9, 7.5, 2.9, 2.5, -90, 150)[1:]]),                         # sharp s
    '¡': (0.0, [dot(0, 3.6), [(0, 6.6), (0, 13)]]),
    '¿': (5.2, shift([arc(2.6, 2.7, 2.6, 2.7, -170, 70)[:-1] + [(2.6, 6.6)], dot(2.6, 9.4)], 5.2, 13.0, -1, -1)),
    'º': (3.6, [ring(1.8, 2.4, 1.8, 2.4), [(0, 6.4), (3.6, 6.4)]]),
    'ª': (3.6, [ring(1.8, 2.4, 1.8, 2.4), [(3.6, 0.0), (3.6, 4.8)], [(0, 6.4), (3.6, 6.4)]]),
    '½': (8.0, [shift([[(0.6, 2.2), (3.2, 0), (3.2, 10)]], 0, 0, 0.6, 0.5)[0], [(6.6, 0), (1.4, 10)],
                     shift([arc(2.9, 3.0, 2.9, 3.0, -168, 28) + [(0, 10), (5.9, 10)]], 4.6, 5.0, 0.58, 0.5)[0]]),
    '¬': (6.0, [[(0, 4.6), (6.0, 4.6), (6.0, 7.4)]]),
    '«': (5.8, [[(2.6, 3.0), (0, 5.8), (2.6, 8.6)], [(5.8, 3.0), (3.2, 5.8), (5.8, 8.6)]]),    # guillemets (Portuguese, Canadian French)
    '»': (5.8, [[(0, 3.0), (2.6, 5.8), (0, 8.6)], [(3.2, 3.0), (5.8, 5.8), (3.2, 8.6)]]),
    '¸': (1.4, [[(1.0, 9.4), (1.4, 11.0), (0, 12.4)]]),                          # cedilla (Canadian French)
}
del GLYPHS['r_']

# accented capitals: base glyph + mark above the cap height (y < 0) or below it
_MARKS = {
    'grave': [[(0, -3.6), (1.8, -1.6)]], 'acute': [[(1.8, -3.6), (0, -1.6)]], 'circ': [[(0, -1.4), (1.8, -3.6), (3.6, -1.4)]],
    'diaer': [dot(0, -2.4), dot(3.0, -2.4)], 'ring': [ring(1.4, -2.9, 1.4, 1.3)], 'tilde': [bez((0, -1.6), (1.2, -3.8), (2.8, -0.4), (4.0, -2.6))],
    'caron': [[(0, -3.6), (1.8, -1.4), (3.6, -3.6)]], 'breve': [arc(1.8, -3.6, 1.8, 1.6, 180, 0)],
}


def _accented(base, mark, mark_width):
    adv, paths = GLYPHS[base]
    dx = (adv - mark_width) / 2
    return (adv, paths + shift(_MARKS[mark], dx, 0))


for _ch, _base, _mark, _w in (('À', 'A', 'grave', 1.8), ('Á', 'A', 'acute', 1.8), ('Â', 'A', 'circ', 3.6), ('Ä', 'A', 'diaer', 3.0),
                              ('Å', 'A', 'ring', 2.8), ('Ã', 'A', 'tilde', 4.0), ('È', 'E', 'grave', 1.8), ('É', 'E', 'acute', 1.8),
                              ('Ê', 'E', 'circ', 3.6), ('Ë', 'E', 'diaer', 3.0), ('Ì', 'I', 'grave', 1.8), ('Í', 'I', 'acute', 1.8),
                              ('Î', 'I', 'circ', 3.6), ('Ï', 'I', 'diaer', 3.0), ('Ò', 'O', 'grave', 1.8), ('Ó', 'O', 'acute', 1.8),
                              ('Ô', 'O', 'circ', 3.6), ('Ö', 'O', 'diaer', 3.0), ('Õ', 'O', 'tilde', 4.0), ('Ù', 'U', 'grave', 1.8),
                              ('Ú', 'U', 'acute', 1.8), ('Û', 'U', 'circ', 3.6), ('Ü', 'U', 'diaer', 3.0), ('Ñ', 'N', 'tilde', 4.0)):
    GLYPHS[_ch] = _accented(_base, _mark, _w)
GLYPHS['Ç'] = (GLYPHS['C'][0], GLYPHS['C'][1] + [[(3.6, 10), (3.9, 11.4), (2.6, 12.6)]])             # C cedilla
for _ch, _base, _mark, _w in (('Š', 'S', 'caron', 3.6), ('Ů', 'U', 'ring', 2.8), ('Ğ', 'G', 'breve', 3.6)):   # Czech, Turkish
    GLYPHS[_ch] = _accented(_base, _mark, _w)
GLYPHS['Ş'] = (GLYPHS['S'][0], GLYPHS['S'][1] + [[(3.0, 10), (3.3, 11.4), (2.0, 12.6)]])             # S cedilla (Turkish)
GLYPHS['Ø'] = (GLYPHS['O'][0], GLYPHS['O'][1] + [[(6.6, -0.6), (0.4, 10.6)]])                        # O slash
GLYPHS['Æ'] = (9.4, [[(0, 10), (4.6, 0), (9.4, 0)], [(4.6, 0), (4.6, 10), (9.4, 10)], [(4.6, 5), (8.8, 5)], [(1.6, 6.6), (4.6, 6.6)]])  # AE

# ---- labels --------------------------------------------------------------------------------------
# A label spec is ('text', string) or ('sym', name) or ('mouse', part).
NAMED = {
    'Esc': ('text', 'Esc'), 'Tab': ('text', 'Tab'), 'Caps': ('text', 'Caps'), 'Ctrl': ('text', 'Ctrl'), 'Alt': ('text', 'Alt'),
    'Bksp': ('text', 'Bksp'), 'Ins': ('text', 'Ins'), 'Del': ('text', 'Del'), 'Home': ('text', 'Home'), 'End': ('text', 'End'),
    'PgUp': ('text', 'PgUp'), 'PgDn': ('text', 'PgDn'), 'Num': ('text', 'Num'), 'Win': ('text', 'Win'), 'Menu': ('text', 'Menu'),
    'Prt': ('text', 'Prt'), 'Pause': ('text', 'Paus'), 'ScrLk': ('text', 'ScrL'),
    'Shift': ('sym', 'shift'), 'Space': ('sym', 'space'), 'Enter': ('sym', 'enter'),
    'Up': ('sym', 'up'), 'Down': ('sym', 'down'), 'Left': ('sym', 'left'), 'Right': ('sym', 'right'),
    'NumMul': ('text', 'N*'), 'NumAdd': ('text', 'N+'), 'NumSub': ('text', 'N-'), 'NumDiv': ('text', 'N/'), 'NumDec': ('text', 'N.'),
}
for _i in range(10):
    NAMED['Num%d' % _i] = ('text', 'N%d' % _i)
for _i in range(1, 25):
    NAMED['F%d' % _i] = ('text', 'F%d' % _i)
# single characters: every capital/digit/punctuation glyph that is not lower case
CHARS = [c for c in GLYPHS if len(c) == 1 and not ('a' <= c <= 'z') and c not in ('µ', 'ß') or c in ('µ', 'ß')]
MOUSE = ['L', 'R', 'M', 'X1', 'X2', 'WU', 'WD']


def char_id(c):
    return 'U%04X' % ord(c)


def key_glyphs():
    """{glyph id: spec} for the keyboard set (named keys and single characters)."""
    out = dict(NAMED)
    for c in CHARS:
        out[char_id(c)] = ('text', c)
    return out


def mouse_glyphs():
    return {p: ('mouse', p) for p in MOUSE}


GLYPH_IDS = None   # filled lazily by qte_icons (the runtime reads pc_assets/qte-glyphs.txt)

# ---- rasteriser ------------------------------------------------------------------------------------


class Canvas:
    """Coverage buffer (floats 0..1, size x size) in sprite pixels; shapes are given in 32-pixel sprite units."""

    def __init__(self, size, zoom=1.0):
        self.n = size; self.k = size / 32.0; self.z = zoom
        self.c = [0.0] * (size * size)

    def _t(self, x, y):
        """Sprite units (zoomed about the centre) to pixels."""
        return ((16 + (x - 16) * self.z) * self.k, (16 + (y - 16) * self.z) * self.k)

    def _span(self, lo, hi):
        return max(0, int(math.floor(lo))), min(self.n - 1, int(math.ceil(hi)))

    def stroke(self, pts, width, op=max):
        """Round-capped strokes along a polyline; width in sprite units."""
        r = width * self.k * self.z / 2; n = self.n; c = self.c
        pts = [self._t(x, y) for x, y in pts]
        if len(pts) == 1:
            pts = pts * 2
        for (ax, ay), (bx, by) in zip(pts, pts[1:]):
            dx, dy = bx - ax, by - ay; ll = dx * dx + dy * dy
            x0, x1 = self._span(min(ax, bx) - r - 1, max(ax, bx) + r + 1)
            y0, y1 = self._span(min(ay, by) - r - 1, max(ay, by) + r + 1)
            for y in range(y0, y1 + 1):
                py = y + 0.5; row = y * n
                for x in range(x0, x1 + 1):
                    px = x + 0.5
                    if ll > 0:
                        t = ((px - ax) * dx + (py - ay) * dy) / ll
                        t = 0.0 if t < 0 else 1.0 if t > 1 else t
                        qx, qy = ax + t * dx - px, ay + t * dy - py
                    else:
                        qx, qy = ax - px, ay - py
                    v = r + 0.5 - math.sqrt(qx * qx + qy * qy)
                    if v > 0:
                        v = 1.0 if v > 1 else v
                        if v > c[row + x]:
                            c[row + x] = v

    def _fill(self, inside_sd, x0, y0, x1, y1, op):
        """Fill by a signed distance function sd(px, py) in pixels (positive inside)."""
        n = self.n; c = self.c
        xa, xb = self._span(x0 - 1, x1 + 1); ya, yb = self._span(y0 - 1, y1 + 1)
        for y in range(ya, yb + 1):
            row = y * n
            for x in range(xa, xb + 1):
                v = inside_sd(x + 0.5, y + 0.5) + 0.5
                v = 0.0 if v < 0 else 1.0 if v > 1 else v
                i = row + x
                if op == 'add':
                    if v > c[i]: c[i] = v
                elif op == 'sub':
                    c[i] = min(c[i], 1.0 - v)
                elif op == 'clip':
                    c[i] = min(c[i], v)

    def poly(self, pts, op='add'):
        pts = [self._t(x, y) for x, y in pts]
        edges = list(zip(pts, pts[1:] + pts[:1]))

        def sd(px, py):
            inside = False; best = 1e9
            for (ax, ay), (bx, by) in edges:
                if (ay > py) != (by > py) and px < ax + (py - ay) * (bx - ax) / (by - ay):
                    inside = not inside
                dx, dy = bx - ax, by - ay; ll = dx * dx + dy * dy
                t = ((px - ax) * dx + (py - ay) * dy) / ll if ll else 0.0
                t = 0.0 if t < 0 else 1.0 if t > 1 else t
                qx, qy = ax + t * dx - px, ay + t * dy - py
                d = qx * qx + qy * qy
                if d < best: best = d
            d = math.sqrt(best)
            return d if inside else -d
        xs = [p[0] for p in pts]; ys = [p[1] for p in pts]
        if op == 'clip':
            self._fill(sd, 0, 0, self.n, self.n, op)
        else:
            self._fill(sd, min(xs), min(ys), max(xs), max(ys), op)

    def rrect(self, x0, y0, x1, y1, radius, op='add'):
        k = self.k * self.z
        cx, cy = self._t((x0 + x1) / 2, (y0 + y1) / 2)
        hx, hy = (x1 - x0) / 2 * k, (y1 - y0) / 2 * k
        r = min(radius * k, hx, hy)

        def sd(px, py):
            qx = abs(px - cx) - (hx - r); qy = abs(py - cy) - (hy - r)
            ox, oy = max(qx, 0.0), max(qy, 0.0)
            return r - (math.sqrt(ox * ox + oy * oy) + min(max(qx, qy), 0.0))
        if op == 'clip':
            self._fill(sd, 0, 0, self.n, self.n, op)
        else:
            self._fill(sd, cx - hx, cy - hy, cx + hx, cy + hy, op)


def _layout_text(text):
    """Polylines for a string in font units, its advance and the stroke weight to use."""
    paths, x = [], 0.0
    for i, ch in enumerate(text):
        adv, ps = GLYPHS[ch]
        paths += shift(ps, x)
        x += adv + 2.9           # gap between centre lines: stroke + spacing
    return paths, x - 2.9


def _text(canvas, text):
    n = len(text)
    # box in sprite units: cap height and the widest the face allows
    cap = {1: 10.6, 2: 8.6, 3: 7.4}.get(n, 6.9)
    weight = {1: 0.205, 2: 0.2, 3: 0.19}.get(n, 0.18)          # stroke as a fraction of the cap height
    maxw = 17.2 if n <= 2 else 18.4
    paths, adv = _layout_text(text)
    pts = [p for q in paths for p in q]
    sw_units = 10.0 * weight / (1 - weight)                     # stroke in font units (ink cap = 10 + sw)
    scale = cap / (10.0 + sw_units)
    xs = [p[0] for p in pts]; ys = [p[1] for p in pts]
    w = (max(xs) - min(xs) + sw_units) * scale
    sx = 1.0 if n <= 2 else 0.8                                 # condensed for 3+ characters
    if w * sx > maxw:
        sx = maxw / w
    h0, h1 = min(ys) - sw_units / 2, max(ys) + sw_units / 2
    cx = (min(xs) + max(xs)) / 2; cy = (h0 + h1) / 2
    stroke_w = sw_units * scale * (sx ** 0.35 if sx < 1 else 1)
    for p in paths:
        canvas.stroke([(16 + (x - cx) * scale * sx, 16 + (y - cy) * scale) for x, y in p], stroke_w)


def _sym(canvas, name):
    c = 16.0
    if name in ('up', 'down', 'left', 'right'):
        s = 6.6
        pts = [(0, -s), (s, -0.4), (s * 0.4, -0.4), (s * 0.4, s), (-s * 0.4, s), (-s * 0.4, -0.4), (-s, -0.4)]
        rot = {'up': lambda x, y: (x, y), 'down': lambda x, y: (x, -y), 'left': lambda x, y: (y, x), 'right': lambda x, y: (-y, x)}[name]
        canvas.poly([(c + rot(x, y)[0], c + rot(x, y)[1]) for x, y in pts])
    elif name == 'shift':
        s = 7.0
        pts = [(c, c - s), (c + s, c), (c + s * 0.45, c), (c + s * 0.45, c + s), (c - s * 0.45, c + s), (c - s * 0.45, c), (c - s, c)]
        canvas.stroke(pts + pts[:2], 1.9)
    elif name == 'space':
        w, h = 8.0, 3.2
        canvas.stroke([(c - w, c - h), (c - w, c + h), (c + w, c + h), (c + w, c - h)], 2.1)
    elif name == 'enter':
        canvas.stroke([(c + 6.0, c - 6.0), (c + 6.0, c + 2.0), (c - 3.2, c + 2.0)], 2.1)
        canvas.poly([(c - 7.6, c + 2.0), (c - 2.6, c - 2.6), (c - 2.6, c + 6.6)])


def _mouse(ink, acc, part, ring_w=1.7):
    """Mouse outline in the glyph colour, the used part in the accent colour."""
    c = 16.0
    small = part in ('WU', 'WD', 'X1', 'X2')
    mw, mh = (10.6, 14.6) if small else (12.6, 17.4)
    cx0 = c + (3.2 if part in ('X1', 'X2') else 0)
    cy0 = c + (0.4 if part in ('WU', 'WD') else 0)
    r = (cx0 - mw / 2, cy0 - mh / 2, cx0 + mw / 2, cy0 + mh / 2)
    split = cy0 - mh * 0.12
    inner = (r[0] + ring_w, r[1] + ring_w, r[2] - ring_w, r[3] - ring_w)
    ink.rrect(*r, mw / 2)
    ink.rrect(*inner, mw / 2 - ring_w, op='sub')
    ink.stroke([(r[0] + 0.5, split), (r[2] - 0.5, split)], 1.4)
    ink.stroke([(cx0, r[1] + 0.5), (cx0, split)], 1.4)
    if part == 'L':
        acc.rrect(inner[0], inner[1], cx0 - 0.7, split - 0.7, 0.6)
    if part == 'R':
        acc.rrect(cx0 + 0.7, inner[1], inner[2], split - 0.7, 0.6)
    if part in ('L', 'R'):
        acc.rrect(*inner, mw / 2 - ring_w, op='clip')
    if part in ('M', 'WU', 'WD'):
        acc.rrect(cx0 - 1.5, r[1] + 2.6, cx0 + 1.5, split - 1.6, 1.5)
    if part in ('WU', 'WD'):
        if part == 'WU':
            y = r[1] - 0.8; acc.poly([(c - 3.8, y + 0.2), (c + 3.8, y + 0.2), (c, y - 3.6)])
        else:
            y = r[3] + 0.8; acc.poly([(c - 3.8, y - 0.2), (c + 3.8, y - 0.2), (c, y + 3.6)])
    if part in ('X1', 'X2'):
        acc.rrect(r[0] - 0.6, cy0 - 0.2, r[0] + 1.6, cy0 + 4.6, 1.0)
        digit = '4' if part == 'X1' else '5'
        adv, paths = GLYPHS[digit]
        sc = 0.58
        for p in paths:
            acc.stroke([(r[0] - 4.4 + x * sc, r[1] - 1.2 + y * sc) for x, y in p], 1.25)


def mask(spec, size, zoom=1.0):
    """{'ink': [...], 'accent': [...] or None} coverage for a label spec at a sprite size (32, 64, 128);
    zoom shrinks the glyph about the centre (the error sprites have a smaller body)."""
    ink = Canvas(size, zoom); acc = None
    kind, value = spec
    if kind == 'text':
        _text(ink, value)
    elif kind == 'sym':
        _sym(ink, value)
    elif kind == 'mouse':
        acc = Canvas(size, zoom); _mouse(ink, acc, value)
    elif kind == 'ps':
        _ps(ink, value)
    else:
        raise ValueError(kind)
    return {'ink': ink.c, 'accent': acc.c if acc else None}


def _ps(canvas, kind):
    c = 16.0; s = 6.2; t = 2.5
    if kind == 'cross':
        canvas.stroke([(c - s, c - s), (c + s, c + s)], t); canvas.stroke([(c - s, c + s), (c + s, c - s)], t)
    elif kind == 'circle':
        canvas.stroke(ring(c, c, s, s), t)
    elif kind == 'square':
        q = s * 0.88; canvas.stroke([(c - q, c - q), (c + q, c - q), (c + q, c + q), (c - q, c + q), (c - q, c - q), (c + q, c - q)], t)
    elif kind == 'triangle':
        p = [(c, c - s * 1.02), (c + s * 1.12, c + s * 0.9), (c - s * 1.12, c + s * 0.9)]
        canvas.stroke(p + p[:2], t)
    else:
        _text(canvas, kind)
