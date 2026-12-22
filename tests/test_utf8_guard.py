"""Unit tests for tools/utf8_guard.py.

    py -3.13 tests/test_utf8_guard.py -v
"""
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'tools'))
import utf8_guard  # noqa: E402

ARROW = b'\xe2\x86\x92'          # U+2192 in UTF-8; this file stays ASCII
GAME_CMAKE = b'project(x C CXX RC)\nif(MSVC)\n    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")\nendif()\n'
EDITOR_CMD = b'@echo off\r\nset "CFLAGS=/nologo /O2 /utf-8 /W3"\r\n'


class TestSpots(unittest.TestCase):
    def test_comments_are_ignored(self):
        src = b'// a ' + ARROW + b'\n/* ' + ARROW + b'\n ' + ARROW + b' */\nint x;\n'
        self.assertEqual(utf8_guard.code_spots(src), [])

    def test_literals_and_code_are_found(self):
        src = (b'int a;\nconst char *s = "x ' + ARROW + b' y";\nchar c = \'' + ARROW + b'\';\nint ' + ARROW + b';\n')
        self.assertEqual(utf8_guard.code_spots(src), [(2, 'string'), (3, 'char'), (4, 'code')])

    def test_escaped_quote_keeps_the_string_open(self):
        src = b'const char *s = "a \\" ' + ARROW + b'"; // ' + ARROW + b'\n'
        self.assertEqual(utf8_guard.code_spots(src), [(1, 'string')])

    def test_comment_markers_inside_a_string_are_text(self):
        src = b'const char *u = "http://x"; int ' + ARROW + b';\n'
        self.assertEqual(utf8_guard.code_spots(src), [(1, 'code')])


class TestCheck(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.put('kit/source/game/CMakeLists.txt', GAME_CMAKE)
        self.put('editor/build.cmd', EDITOR_CMD)
        self.put('kit/source/runtime/src/log.c', b'void f(void) { log("a ' + ARROW + b' b"); }\n')
        self.put('kit/source/game/src/app.rc', b'// ' + ARROW + b'\nIDI_ICON1 ICON "a.ico"\n')
        self.put('editor/src/ok.cpp', b'// ' + ARROW + b' only in a comment\nint main() { return 0; }\n')

    def tearDown(self):
        self.tmp.cleanup()

    def put(self, rel, data):
        p = self.root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)

    def run_check(self):
        return utf8_guard.check(self.root)

    def test_pass_with_the_flag(self):
        ok, out = self.run_check()
        self.assertTrue(ok, out)
        self.assertIn('1 with non-ASCII outside comments', out[0])

    def test_fail_without_the_flag(self):
        self.put('kit/source/game/CMakeLists.txt', b'project(x C CXX RC)\n')
        ok, out = self.run_check()
        self.assertFalse(ok)
        self.assertTrue(any('kit/source/runtime/src/log.c:1 (string)' in line for line in out), out)

    def test_commented_out_flag_is_no_flag(self):
        self.put('kit/source/game/CMakeLists.txt', b'project(x)\n# add_compile_options("/utf-8")\n')
        ok, _ = self.run_check()
        self.assertFalse(ok)

    def test_ascii_sources_need_no_flag(self):
        self.put('kit/source/game/CMakeLists.txt', b'project(x C CXX RC)\n')
        self.put('kit/source/runtime/src/log.c', b'void f(void) { log("a -> b"); } /* ' + ARROW + b' */\n')
        ok, out = self.run_check()
        self.assertTrue(ok, out)

    def test_editor_flag_and_third_party_folders(self):
        self.put('editor/build.cmd', b'@echo off\r\nset "CFLAGS=/nologo /O2"\r\n')
        self.put('editor/vendor/lib/LICENSE.txt', b'license')
        self.put('editor/vendor/lib/lib.cpp', b'const char *s = "' + ARROW + b'";\n')
        ok, out = self.run_check()
        self.assertTrue(ok, out)                                   # third-party code is not ours to rewrite
        self.put('editor/src/bad.cpp', b'const char *s = "' + ARROW + b'";\n')
        ok, out = self.run_check()
        self.assertFalse(ok)
        self.assertTrue(any(line.startswith('FAIL editor') for line in out), out)

    def test_rc_needs_a_code_page_pragma(self):
        self.put('kit/source/game/src/app.rc', b'STRINGTABLE { 1 "' + ARROW + b'" }\n')
        ok, out = self.run_check()
        self.assertFalse(ok)
        self.put('kit/source/game/src/app.rc', b'#pragma code_page(65001)\nSTRINGTABLE { 1 "' + ARROW + b'" }\n')
        ok, out = self.run_check()
        self.assertTrue(ok, out)


class TestRepository(unittest.TestCase):
    def test_this_checkout_passes(self):
        ok, out = utf8_guard.check(REPO)
        self.assertTrue(ok, '\n'.join(out))


if __name__ == '__main__':
    unittest.main()
