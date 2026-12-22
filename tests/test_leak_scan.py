"""Unit tests for tools/leak_scan.py.

    py -3.13 tests/test_leak_scan.py -v
"""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / 'tools' / 'leak_scan.py'

sys.path.insert(0, str(REPO / 'tools'))
import leak_scan  # noqa: E402


# 60-token C function used to test detection across formatting/comment/literal edits.
SAMPLE_60_PRIV = """\
/* Reference header comment */
#include <stdint.h>

static uint32_t mix_state(uint32_t *buf, uint32_t count, uint32_t seed) {
    uint32_t acc = seed ^ 0x12345678u;
    const char *tag = "private_tag";
    char sep = ':';
    for (uint32_t i = 0; i < count; ++i) {
        acc = (acc * 33u) + buf[i] + (uint32_t)tag[0] + (uint32_t)sep;
    }
    return acc;
}
"""

SAMPLE_60_PUB = """\
/* Leading comment
 * spanning multiple lines
 */
#include <stdint.h>

// Rewritten comments, whitespace, and literals, same token structure:
static uint32_t
mix_state(
    uint32_t *buf,
    uint32_t count,
    uint32_t seed
) {
    /* inline comment */
    uint32_t acc = seed ^ 0xDEADBEEFu;
    const char *tag = "different_string";
    char sep = '/';
    for (uint32_t i = 0; i < count; ++i) {
        acc = (acc * 17u) + buf[i] + (uint32_t)tag[0] + (uint32_t)sep;
    }
    return acc;
}
"""

SAMPLE_20 = """\
int add_pair(int a, int b) {
    int sum = a + b + 1;
    return sum;
}
"""

UNRELATED_PRIV = """\
typedef struct {
    float x;
    float y;
    float z;
} vec3_t;

float dot3(const vec3_t *a, const vec3_t *b) {
    return a->x * b->x + a->y * b->y + a->z * b->z;
}
"""

UNRELATED_PUB = """\
enum status_code {
    STATUS_OK = 0,
    STATUS_ERR = -1
};

int check_flag(unsigned mask, unsigned bit) {
    return (mask & (1u << bit)) ? STATUS_OK : STATUS_ERR;
}
"""


def run_cli(*args):
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
    )


class LeakScanTests(unittest.TestCase):
    def test_sample_token_counts(self):
        toks60, _ = leak_scan.tokenize(SAMPLE_60_PRIV)
        toks20, _ = leak_scan.tokenize(SAMPLE_20)
        self.assertGreaterEqual(len(toks60), 60)
        self.assertLess(len(toks20), 40)

    def test_planted_60_token_copy_is_caught(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            priv = root / 'priv'
            pub = root / 'pub'
            (priv / 'sub').mkdir(parents=True)
            (pub / 'src').mkdir(parents=True)
            (priv / 'sub' / 'ref.c').write_text(SAMPLE_60_PRIV, encoding='utf-8')
            (pub / 'src' / 'impl.c').write_text(SAMPLE_60_PUB, encoding='utf-8')

            res = run_cli('--private', str(priv), '--public', str(pub), '--threshold', '40')
            self.assertEqual(res.returncode, 1, msg=res.stdout + res.stderr)
            self.assertIn('src/impl.c:4 <-> sub/ref.c:2', res.stdout)
            self.assertIn('tokens)', res.stdout)

    def test_20_token_copy_is_not_caught(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            priv = root / 'priv'
            pub = root / 'pub'
            priv.mkdir()
            pub.mkdir()
            (priv / 'small.c').write_text(SAMPLE_20, encoding='utf-8')
            (pub / 'small.c').write_text(SAMPLE_20, encoding='utf-8')

            res = run_cli('--private', str(priv), '--public', str(pub), '--threshold', '40')
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn('leak scan: 0 hit(s)', res.stdout)

    def test_unrelated_code_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            priv = root / 'priv'
            pub = root / 'pub'
            priv.mkdir()
            pub.mkdir()
            (priv / 'math.c').write_text(UNRELATED_PRIV, encoding='utf-8')
            (pub / 'flags.c').write_text(UNRELATED_PUB, encoding='utf-8')

            res = run_cli('--private', str(priv), '--public', str(pub), '--threshold', '40')
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn('leak scan: 0 hit(s)', res.stdout)

    def test_exclusion_suppresses_matching_vocabulary(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            priv = root / 'priv'
            pub = root / 'pub'
            priv.mkdir()
            pub.mkdir()
            (priv / 'ref.c').write_text(SAMPLE_60_PRIV, encoding='utf-8')
            (pub / 'impl.c').write_text(SAMPLE_60_PUB, encoding='utf-8')

            excl = root / 'exclusions.json'
            excl.write_text(
                json.dumps({
                    'exclusions': [
                        {
                            'tokens': SAMPLE_60_PRIV,
                            'reason': 'shared boilerplate fixture for unit test',
                        }
                    ]
                }),
                encoding='utf-8',
            )

            res = run_cli(
                '--private', str(priv),
                '--public', str(pub),
                '--threshold', '40',
                '--exclusions', str(excl),
            )
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn('leak scan: 0 hit(s)', res.stdout)

    def test_unrelated_numeric_tables_do_not_collide(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            priv = root / 'priv'
            pub = root / 'pub'
            priv.mkdir()
            pub.mkdir()
            nums_a = ', '.join(str(i) for i in range(60))
            nums_b = ', '.join(str(1000 + i * 7) for i in range(60))
            (priv / 'tbl_a.c').write_text(f'static const int a[60] = {{ {nums_a} }};\n', encoding='utf-8')
            (pub / 'tbl_b.c').write_text(f'static const int b[60] = {{ {nums_b} }};\n', encoding='utf-8')

            res = run_cli('--private', str(priv), '--public', str(pub), '--threshold', '40')
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn('leak scan: 0 hit(s)', res.stdout)


if __name__ == '__main__':
    unittest.main()
