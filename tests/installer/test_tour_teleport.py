"""1.2.4: the bots' set-down (body_teleport, used by the install-time shader seed's tour and FrozenPilot) writes actor+0x4C0
only for the walkers. In a tank that is the inside of the MOPH physics component at +0x488 (+0x4C8 = the vtable of its current
transform), and the write crashed the seed harvest ([ICALL] ... ecx = tank + 0x4C8, then an access violation in sub_002ADDE0).
"""
import re, sys, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (never the real %LOCALAPPDATA%\MechAssault2)

REPO = Path(__file__).resolve().parents[2]
BOTS = REPO / 'kit' / 'source' / 'game' / 'src' / 'bots'


class TourTeleport(unittest.TestCase):
    def body(self):
        src = (BOTS / 'ma2_bot_ctrl.c').read_text(encoding='utf-8')
        i = src.index('static void body_teleport(uint32_t a, Ma2Vec3 p)')
        return src[i:src.index('\n}\n', i)]

    def test_physics_position_only_for_walkers(self):
        b = self.body()
        writes = [l for l in b.splitlines() if 'a + 0x4C' in l]
        self.assertEqual(len(writes), 1, writes)
        w = writes[0]
        self.assertRegex(w, r'if \(k == MA2_KIND_PILOT \|\| k == MA2_KIND_MECH \|\| k == MA2_KIND_BATTLEARMOR\)')
        self.assertIn('const int k = actor_kind(a);', b)
        self.assertNotRegex(b, r'(?m)^\s*MEMF\(a \+ 0x4C0\)')                 # no unconditional write left

    def test_actor_kind_is_visible(self):
        core = (BOTS / 'ma2_bots_core.c').read_text(encoding='utf-8')
        self.assertLess(core.index('static int actor_kind(uint32_t a)'), core.index('#include "ma2_bot_ctrl.c"'))


if __name__ == '__main__':
    unittest.main(verbosity=2)
