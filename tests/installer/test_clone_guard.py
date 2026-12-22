"""1.2.4 CloneGuard (soak 1.2.4 Finding 3): an entity set never copies a member list whose end lies before its begin.

Checks the patch set hooks MoeEntitySet_CloneProps (sub_000B7000) before its copy, the off switch and the log line, and
builds + runs the C unit test tests/game/clone_guard_test.c (a model of the copy: the Rush Hour list asks the heap for
-5064384 bytes before, and is skipped after) when the MSVC x64 tools are found (else that test is skipped).
"""
import json, re, subprocess, sys, tempfile, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402  (never the real %LOCALAPPDATA%\MechAssault2; first, before any installer import)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
KIT = REPO / 'kit'
SRC = KIT / 'source' / 'game' / 'src'
sys.path.insert(0, str(HERE))
from test_update_notice import vcvars, NO_WINDOW                         # noqa: E402


class CloneGuard(unittest.TestCase):
    def test_copy_hooked(self):
        ops = json.loads((KIT / 'patches' / 'diff' / 'recomp_0019.c.json').read_text(encoding='utf-8'))
        lines = [l for op in ops for l in op[2] if isinstance(l, str)]
        self.assertIn('int ma2_clone_guard(uint32_t self, uint32_t src, uint32_t sp);\r\n', lines)
        hook = [l for l in lines if l.lstrip().startswith('if (ma2_clone_guard(ecx, MEM32(esp + 4), esp)) { eax = 0; esp += 12; return; }')]
        self.assertEqual(len(hook), 1, lines)
        man = json.loads((KIT / 'patches' / 'manifest.json').read_text(encoding='utf-8'))
        self.assertIn('recomp_0019.c', man['patched'])
        self.assertNotIn('sub_000B7000', (KIT / 'patches' / 'fastcode' / 'fastcode_hot.txt').read_text(encoding='utf-8'))

    def test_dead_unit_hooked(self):
        ops = json.loads((KIT / 'patches' / 'diff' / 'recomp_0021.c.json').read_text(encoding='utf-8'))
        lines = [l for op in ops for l in op[2] if isinstance(l, str)]
        self.assertIn('int ma2_dead_unit(uint32_t ent);\r\n', lines)
        hook = [l for l in lines if l.lstrip().startswith('if (ma2_dead_unit(edi)) goto loc_000C8E92;')]
        self.assertEqual(len(hook), 1, lines)
        spec = json.loads((KIT / 'patches' / 'fastcode' / 'fastcode.json').read_text(encoding='utf-8'))
        self.assertIn('sub_000C8E6A', spec['force'])            # hot: its fast copy keeps the hook
        src = (SRC / 'recomp_manual.c').read_text(encoding='utf-8')
        self.assertIn('dot_env("RECOMP_DEAD_UNIT_GUARD", 1)', src)
        self.assertIn('int ma2_dead_unit(uint32_t ent)', src)

    def test_dead_this_in_every_call_macro(self):
        ops = json.loads((KIT / 'patches' / 'diff' / 'recomp_types.h.json').read_text(encoding='utf-8'))
        lines = [l for op in ops for l in op[2] if isinstance(l, str)]
        self.assertTrue(any(l.startswith('#define MA2_DEAD_THIS(self)') and '0x004643A4u' in l for l in lines), lines)
        guards = [l.strip() for l in lines if l.lstrip().startswith('if (MA2_DEAD_THIS(ecx) && ma2_dead_this_call(ecx, _va, ')]
        self.assertEqual(len(guards), 4, guards)                   # SAFE, SAFE_CC, SAFE_AT, SAFE_AT_CC
        # review 124d CG-1: the helper sets esp as the target's own ret would; the macro's restore is only the fallback
        # (_purecall): before the pushes at a callee-cleanup site, the return address at a caller-cleanup site
        self.assertEqual(sum(', (saved_esp))) { eax = 0; break; }' in g for g in guards), 2, guards)
        self.assertEqual(sum(', g_esp + 4)) { eax = 0; break; }' in g for g in guards), 2, guards)
        self.assertFalse(any('g_esp = ' in g or 'g_esp += ' in g for g in guards), guards)
        self.assertIn('int ma2_dead_this_call(uint32_t self, uint32_t va, uint32_t site, uint32_t fallback_esp);', [l.strip() for l in lines])
        src = (SRC / 'recomp_manual.c').read_text(encoding='utf-8')
        self.assertIn('dot_env("RECOMP_DEAD_THIS_GUARD", 1)', src)
        self.assertIn('int ma2_dead_this_call(uint32_t self, uint32_t va, uint32_t site, uint32_t fallback_esp)', src)
        self.assertIn('0x000B7000u', src[src.index('k_dead_vt_code'):][:900])   # CloneProps: the Rush Hour target

    def test_dead_this_pops_what_the_target_pops(self):
        # review 124d CG-1: bytes each target's ret pops after the return address, read from the generated code
        # ('/* ret N */' in each function; _purecall never returns)
        want = {0x000B2790: 4, 0x00307F0E: None, 0x000B67A0: 4, 0x000B67D0: 0, 0x000B5A00: 4, 0x000B2870: 0,
                0x000B6920: 4, 0x000B6C40: 4, 0x000B68A0: 4, 0x002B26D0: 8, 0x000B6ED0: 4, 0x000B6F10: 0,
                0x00073660: 4, 0x000B27E0: 4, 0x000B61C0: 0, 0x00030440: 0, 0x000B6900: 0, 0x000B27F0: 0,
                0x000B6F20: 8, 0x000B7000: 8, 0x000B2860: 4, 0x000B2A60: 8, 0x000B2A70: 12, 0x0005F0C0: 4, 0x000B6840: 0}
        src = (SRC / 'recomp_manual.c').read_text(encoding='utf-8')
        def table(name):
            body = src[src.index(name):]
            body = re.sub(r'/[*].*?[*]/', '', body[body.index('{') + 1:body.index('}')], flags=re.S)
            return [t.strip() for t in body.split(',') if t.strip()]
        code = [int(t.rstrip('u'), 16) for t in table('k_dead_vt_code[] =')]
        pops = [None if t == 'DEAD_POP_NEVER' else int(t) for t in table('k_dead_vt_pop[] =')]
        self.assertEqual(len(code), 25)
        self.assertEqual(dict(zip(code, pops)), want)
        fn = src[src.index('int ma2_dead_this_call('):][:1600]
        self.assertIn('g_esp = k_dead_vt_pop[i] == DEAD_POP_NEVER ? fallback_esp : g_esp + 4u + k_dead_vt_pop[i];', fn)
        self.assertLess(fn.index('g_esp = k_dead_vt_pop'), fn.index('return 1;'))

    def test_bots_never_call_a_destroyed_entity(self):
        bots = SRC / 'bots'
        core = (bots / 'ma2_bots_core.c').read_text(encoding='utf-8')
        obj = (bots / 'ma2_bot_objective.c').read_text(encoding='utf-8')
        self.assertIn('#define BOT_DEAD_VT 0x004643A4u', core)
        self.assertIn('env_int("RECOMP_DEAD_THIS_GUARD", 1)', core)
        for name, text in (('vcall0', core), ('vcall1', obj)):          # every bots' virtual-call helper
            body = text[text.index('static uint32_t %s(' % name):][:600]
            self.assertIn('if (bot_dead_entity(obj, vt, slot, ret_site)) return 0;', body, name)
            self.assertLess(body.index('bot_dead_entity'), body.index('resolve('), name)   # before the call is resolved
        pa = core[core.index('static uint32_t player_actor('):][:400]
        # review 124d CG-2: the walk skips a destroyed entity without counting refused calls; one line per entity
        self.assertIn('!bot_dead_linked(e)', pa)
        self.assertNotIn('bot_dead_entity', pa)
        linked = core[core.index('static int bot_dead_linked('):][:900]
        self.assertIn('env_int("RECOMP_DEAD_THIS_GUARD", 1)', linked)
        self.assertIn('seen[nseen++] = e;', linked)
        self.assertNotIn('hits', linked)

    def test_bots_drop_a_kept_pointer_whose_entity_is_gone(self):
        bots = SRC / 'bots'
        core = (bots / 'ma2_bots_core.c').read_text(encoding='utf-8')
        obj = (bots / 'ma2_bot_objective.c').read_text(encoding='utf-8')
        self.assertIn('env_int("RECOMP_BOT_ENT_STAMP", 1)', core)
        self.assertIn('return gva_ok(e, 0x30) && MEM32(e) == vt && MEM32(e + 0x2C) == uid;', core)
        self.assertIn('g_obj.vt[i] = MEM32(e); g_obj.uid[i] = MEM32(e + 0x2C);', obj)       # stamped when listed
        upd = obj[obj.index('static void objective_update('):]
        self.assertLess(upd.index('ent_same(e, g_obj.vt[i], g_obj.uid[i])'), upd.index('actor_int(e, 0x74'))   # before any read
        bv = core[core.index('static int bld_view('):][:1600]
        self.assertLess(bv.index('ent_same(e, g_bld_stamp[k].vt'), bv.index('actor_int(e, 0x74'))
        self.assertIn('return bld_view(ent, out, 0); }', core)                               # a kept pointer: verified
        self.assertIn('if (bld_view(hit, out, 1)) return 1;', core)                          # a ray hit: stamped

    def test_switch_and_helper(self):
        src = (SRC / 'recomp_manual.c').read_text(encoding='utf-8')
        self.assertIn('dot_env("RECOMP_CLONE_GUARD", 1)', src)
        self.assertIn('int ma2_clone_guard(uint32_t self, uint32_t src, uint32_t sp)', src)
        (SRC / 'ma2_clone_guard.h').read_bytes().decode('ascii')
        self.assertIn('\\n"', src[src.index('[CLONE-GUARD] skipped'):][:400])  # the log line ends with its own line end

    def test_c_unit_test(self):
        bat = vcvars()
        if not bat:
            self.skipTest('MSVC x64 tools not found')
        with tempfile.TemporaryDirectory() as out:
            exe = Path(out) / 'clone_guard_test.exe'
            script = Path(out) / 'build.cmd'
            script.write_text('@echo off\r\ncall "%s" >nul || exit /b 9\r\n'
                              'cl /nologo /W3 /WX tests\\game\\clone_guard_test.c /Fo"%s\\\\" /Fe"%s"\r\n' % (bat, out, exe),
                              encoding='ascii')
            r = subprocess.run(['cmd', '/d', '/c', str(script)], cwd=REPO, capture_output=True, text=True, creationflags=NO_WINDOW,
                               timeout=600)
            self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-2000:])
            r = subprocess.run([str(exe)], capture_output=True, text=True, creationflags=NO_WINDOW, timeout=120)
            self.assertEqual(r.returncode, 0, r.stdout)
            self.assertRegex(r.stdout, r'clone_guard_test: \d+ checks, 0 failed')
            self.assertIn('before: CloneProps asked HeapAlloc for -5064384 bytes', r.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
