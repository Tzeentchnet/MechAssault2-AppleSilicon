"""1.2.6 ProjectileNanGuard (report 194407): a projectile whose position is not a number is deleted.

Checks the patch set hooks MAProjectile_Update (sub_000EE7FD) right after its position read and sends it to the game's
own SetDeferredDeleteFlag call, that FastCode keeps the hook in the fast copy (force), the off switch, the test hook and
the log line.
"""
import json, sys, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (never the real %LOCALAPPDATA%\MechAssault2)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
KIT = REPO / 'kit'
SRC = KIT / 'source' / 'game' / 'src'


class ProjectileNanGuard(unittest.TestCase):
    def test_update_hooked(self):
        ops = json.loads((KIT / 'patches' / 'diff' / 'recomp_0024.c.json').read_text(encoding='utf-8'))
        lines = [l for op in ops for l in op[2] if isinstance(l, str)]
        self.assertTrue(any(l.startswith('int ma2_projectile_nan(uint32_t proj, uint32_t pos);') for l in lines), lines)
        hook = [l for l in lines if l.lstrip().startswith('if (ma2_projectile_nan(edi, esi)) goto loc_000EEA75;')]
        self.assertEqual(len(hook), 1, lines)
        man = json.loads((KIT / 'patches' / 'manifest.json').read_text(encoding='utf-8'))
        self.assertIn('recomp_0024.c', man['patched'])
        spec = json.loads((KIT / 'patches' / 'fastcode' / 'fastcode.json').read_text(encoding='utf-8'))
        self.assertIn('sub_000EE7FD', spec['force'])            # hot: its fast copy keeps the hook

    def test_switch_and_helper(self):
        src = (SRC / 'recomp_manual.c').read_text(encoding='utf-8')
        self.assertIn('dot_env("RECOMP_PROJECTILE_NAN_GUARD", 1)', src)
        self.assertIn('getenv("RECOMP_TEST_PROJECTILE_NAN")', src)
        fn = src[src.index('int ma2_projectile_nan(uint32_t proj, uint32_t pos)'):][:2600]
        self.assertLess(fn.index('if (!on'), fn.index('ma2_pg_bad_pos(b)'))
        self.assertIn('\\n"', fn[fn.index('[PROJ-NAN] deleted'):][:400])   # the log line ends with its own line end
        (SRC / 'ma2_projectile_guard.h').read_bytes().decode('ascii')


    def test_bots_never_aim_with_nan(self):
        # PROJ-NAN lane N5: NaN-blind comparisons let one NaN shot poison a weapon's learnt speed, and every later bot
        # shot with that weapon was fired at a NaN point
        ctrl = (SRC / 'bots' / 'ma2_bot_ctrl.c').read_text(encoding='utf-8')
        self.assertIn('if (!(sp >= 20.f && sp <= 3000.f)) continue;', ctrl)
        self.assertIn('if (!(sp > 0.f)) { c7_add("F41", "no_speed", 1); return z; }', ctrl)
        lead = ctrl[ctrl.index('static Ma2Vec3 lead_off('):][:2500]
        self.assertLess(lead.index('if (!isfinite(m))'), lead.index('if (m > 40.f)'))
        fire = ctrl[ctrl.index('static int ai_fire_off(uint32_t ai, uint32_t weapon, uint32_t tgt, Ma2Vec3 from, const Ma2Vec3 *off)\n{'
                               if '\r\n' not in ctrl else 'static int ai_fire_off(uint32_t ai, uint32_t weapon, uint32_t tgt, Ma2Vec3 from, const Ma2Vec3 *off)\r\n{'):][:2500]
        self.assertIn('c7_add("F41", "nan_aim", 1); return -1; }', fire)
        self.assertLess(fire.index('nan_aim'), fire.index('f();'))

    def test_bots_skip_an_actor_with_no_usable_position(self):
        # PROJ-NAN lane N5 #2: actor_pos fell back to +0x4C0, which is not a position on tanks and flyers
        core = (SRC / 'bots' / 'ma2_bots_core.c').read_text(encoding='utf-8')
        fn = core[core.index('static int actor_pos_ok(uint32_t a, Ma2Vec3 *out)'):][:2500]
        self.assertLess(fn.index('f = read_vec3(a + 0x4C0);'), fn.index('if (pos_sane(f)) { *out = f; return 1; }'))
        self.assertIn('out->x = out->y = out->z = 0.f;', fn)
        self.assertIn('[BOT-POS] no usable position', fn)
        self.assertIn('v->alive = hp > 0 && pos_ok;', core)
        self.assertIn('if (!actor_pos_ok(e, &pos)) continue;', core)
        self.assertIn('if (!actor_pos_ok(e, &vv.pos)) continue;', core)

if __name__ == '__main__':
    unittest.main(verbosity=2)
