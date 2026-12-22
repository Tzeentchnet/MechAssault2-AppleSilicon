"""Seed-harvest walk (test tooling): after a match that ends by itself the walk leaves the Briefing Room.

Esc in the Briefing Room opens Multi_quit_RR_host.ggf (menu 0x0048C938). The walk used to press Esc there too, which only put
the Briefing Room back: about 80 rounds, until the title heap ran out (soak 1.2.4, soak-td). It now answers that dialog as it
answers the pause menu's quit box (Yes, action 1, with every item tried in turn as a fallback).
"""
import re, sys, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (first, like every installer suite)

SCN = Path(__file__).resolve().parents[2] / 'kit' / 'source' / 'game' / 'src' / 'scenario' / 'ma2_scenario.c'


class LobbyQuit(unittest.TestCase):
    def test_lobby_quit_dialog_is_confirmed_not_escaped(self):
        src = SCN.read_text(encoding='utf-8')
        self.assertRegex(src, r'#define LOBBY_QUIT_VT\s+0x0048C938u')
        walk = src[src.index('static int harvest_frame('):]
        walk = walk[:walk.index('\n}')]
        case = re.search(r'case QUIT_CONFIRM_VT:[^\n]*\n\s*case LOBBY_QUIT_VT: \{', walk)
        self.assertIsNotNone(case, 'the Briefing Room quit dialog shares the quit box answer')
        body = walk[case.end():]
        body = body[:body.index('break;')]
        self.assertIn('harvest_click(object, w);', body)
        self.assertIn('MEM32(items[i] + 0x70) == 1u', body)          # Yes


if __name__ == '__main__':
    unittest.main(verbosity=2)
