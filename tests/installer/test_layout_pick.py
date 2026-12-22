"""linux-proton-121: the Wine/Proton-only free-base search of the memory layout (runtime/src/kernel/xbox_layout_pick.h).

Checks that xbox_memory_layout.c tries the search only under Wine and only before the 256 MB fixed base, and builds + runs
tests/game/layout_pick_test.c when the MSVC x64 tools are found (else that test is skipped).
"""
import re, sys, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402  (11-25: never the real %LOCALAPPDATA%\MechAssault2; first, before any installer import)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
KERNEL = REPO / 'kit' / 'source' / 'runtime' / 'src' / 'kernel'
sys.path.insert(0, str(HERE))
from test_power_118 import PowerThrottle                                   # noqa: E402  (its c_test builds and runs a tests/game C test)


class LayoutPick(unittest.TestCase):
    def test_search_is_wine_only_and_after_the_fixed_low_bases(self):
        src = (KERNEL / 'xbox_memory_layout.c').read_text(encoding='utf-8')
        self.assertIn('#include "xbox_layout_pick.h"', src)
        m = re.search(r'if \(try_bases\[i\] == 0x10000000 && xbox_layout_under_wine\(\)\)', src)
        self.assertTrue(m, 'the search must be gated on Wine and placed at the 256 MB entry')
        bases = re.search(r'try_bases\[\] = \{(.*?)\};', src, re.S).group(1)
        self.assertLess(bases.index('XBOX_BASE_ADDRESS'), bases.index('0x10000000'))     # the fixed low bases still come first
        hdr = (KERNEL / 'xbox_layout_pick.h').read_text(encoding='utf-8')
        self.assertIn('"wine_get_version"', hdr)

    def test_isinf_rewrite_is_wine_only(self):
        """Proton's vkd3d-shader stops on isinf(); under Wine only, the generated fog test is rewritten to the same bit test."""
        src = (KERNEL / 'nv2a_shader_cache.c').read_text(encoding='utf-8')
        self.assertIn('if(!shader_under_wine() || length<sizeof(from))return NULL;', src)
        self.assertIn('"isinf(distance)"', src)
        self.assertIn('((asuint(distance)&0x7FFFFFFFu)==0x7F800000u)', src)
        self.assertIn('shader_path(source,length,entry,profile,path)', src)        # the cache key stays the original source
        vsh = (KERNEL / 'nv2a_gpu_vsh.c').read_text(encoding='utf-8')
        self.assertEqual(vsh.count('isinf('), 1, 'a new isinf() use needs the Wine rewrite too')
        self.assertIn('isinf(distance)', vsh)

    def test_hang_question_and_launch_line_wine_only(self):
        """Under Wine the freeze question waits 300 s (a slow first load on a software GPU is not a hang); Windows keeps 90 s.
        The [LAUNCH] host line is printed only when ntdll has wine_get_version."""
        main = (REPO / 'kit' / 'source' / 'game' / 'src' / 'main.c').read_text(encoding='utf-8')
        self.assertIn('host_wine_version() ? 300000u : 90000u', main)
        self.assertIn('[LAUNCH] host=wine-%s on %s %s%s', main)
        self.assertIn('if (wv) {', main)

    def test_wine_launcher_settings_keys_match_the_profile(self):
        """Wine only: the keys taken from the install folder's pc_settings.ini (RecompLauncher's Settings tab on Linux) are exactly
        the keys recomplauncher.json's settings set; the merge is gated on RECOMPLAUNCHER and wine_get_version."""
        import json
        src = (REPO / 'kit' / 'source' / 'game' / 'src' / 'pc_storage.c').read_text(encoding='utf-8')
        block = src[src.index('launcher_keys[][2] = {'):src.index('};', src.index('launcher_keys[][2] = {'))]
        keys = set(re.findall(r'\{"(\w+)", "(\w+)"\}', block))
        prof = json.loads((REPO / 'recomplauncher.json').read_text(encoding='utf-8'))
        want = {tuple(k.split('/')) for st in prof['settings'] for ch in st['choices'] for k in ch['set']}
        self.assertEqual(keys, want)
        self.assertIn('if (!launcher || !*launcher || !running_under_wine()) return;', src)

    def test_windows_early_hold_and_search(self):
        """1.2.2 (report OQJ672): on Windows the layout is held from the first line of WinMain, the 256 MB fixed base (dead
        there: mirror 27 covers the shared user data page at 0x7FFE0000) is preceded by the free-base search, every held
        window is released just before it is mapped, and a failure logs what is in the way."""
        src = (KERNEL / 'xbox_memory_layout.c').read_text(encoding='utf-8')
        self.assertIn('if (try_bases[i] == 0x10000000 && !s_layout_legacy && !xbox_layout_under_wine()) {', src)
        self.assertIn('if (xbox_layout_under_wine()) return;              /* Wine/Proton: unchanged', src)
        for window in ('contig_native, XBOX_CONTIG_SIZE', 'nv2a_native, XBOX_NV2A_SIZE', 'mcpx_native, XBOX_MCPX_SIZE',
                       'flash_native, XBOX_FLASH_SIZE', 'mirror_base, g_memory_size', 'tiled_native, tiled_size',
                       's_hold_base, g_memory_size'):
            self.assertIn('LAYOUT_HOLD_RELEASE(%s);' % window, src)
        self.assertEqual(src.count('layout_report_occupants();'), 2)               # base view failed, or a required window
        init = src[src.index('BOOL xbox_MemoryLayoutInit('):]
        self.assertLess(init.index('layout_hold_release_all();          /* anything not mapped over'),
                        init.index('if (s_layout_failed) {'))
        main = (REPO / 'kit' / 'source' / 'game' / 'src' / 'main.c').read_text(encoding='utf-8')
        winmain = main[main.index('int WINAPI WinMain('):]
        self.assertLess(winmain.index('xbox_MemoryLayoutEarlyHold();'), winmain.index('configure_logging();'))
        self.assertLess(winmain.index('xbox_MemoryLayoutEarlyHold();'), winmain.index('xbox_MemoryLayoutInit('))
        self.assertIn('"%s, loaded into the game by another program, is in the way. "', main)

    def test_c_unit_test(self):
        PowerThrottle.c_test(self, 'layout_pick_test')


if __name__ == '__main__':
    unittest.main(verbosity=2)
