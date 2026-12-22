"""1.2.3 (BRIEF-heap): the game ran its guest heap out on a long campaign session (xbox_HeapAlloc out of memory,
requested 4984400, then Memory.cpp HeapAlloc Failed and a hang). Cause: the XAPI heap reserves each new segment at
twice the last size (16 MB after 8 MB) and commits only what it uses; a reservation costs the console nothing but
costs the flat guest heap its whole size. Fix: its two reservation calls are refused while the heap's largest free
range is under the request + 16 MB (never at 2 MB or less), and the title's own retry takes a smaller segment.
  - the rule (kernel/xbox_heap_segment.h) against the title's halving retry: tests/game/heap_segment_test.c;
  - main.c registers exactly the two RtlpExtendHeap return addresses, 16 MB margin, 2 MB floor, off with
    RECOMP_HEAP_SEGMENTS=0; the bridge refuses only a pure MEM_RESERVE with no base, before the heap takes it;
  - the per-level [HEAP] line (level mount and unmount) is in the scenario hooks.
Run with Python 3.13:  python -B test_heap_123.py
"""
import re, sys, unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import isolate                                                               # noqa: E402,F401  (never the real %LOCALAPPDATA%; first)
import test_snd_122                                                           # noqa: E402  (its C test helper)

REPO = HERE.parents[1]
SRC = REPO / 'kit' / 'source'
KERNEL = SRC / 'runtime' / 'src' / 'kernel'


class Wiring(unittest.TestCase):
    def test_main_registers_the_two_sites(self):
        src = (SRC / 'game' / 'src' / 'main.c').read_text(encoding='utf-8')
        body = src[src.index('RtlpExtendHeap 0x002BA28A'):]
        body = body[:body.index('    }\n')]
        self.assertIn('{ 0x002BA342u, 0x002BA368u }', body)
        self.assertIn('xbox_HeapSegmentPolicy(sites, 2, margin << 20, 2u << 20)', body)
        self.assertIn('uint32_t margin = 16u;', body)
        self.assertIn('RECOMP_HEAP_SEGMENTS', body)

    def test_bridge_refuses_only_pure_reserves(self):
        src = (KERNEL / 'kernel_bridge.c').read_text(encoding='utf-8')
        i = src.index('xbox_HeapRefuseSegment(size, g_xbox_kernel_caller)')
        head = src[i - 400:i]
        self.assertIn('(alloc_type & 0x3000) == 0x2000 && base_hint == 0', head)
        # pure reservations are whole pages (the halving retry asks for odd sizes)
        self.assertIn("if ((alloc_type & 0x3000) == 0x2000 && size <= 0xFFFFF000u)", src)
        self.assertIn("size = (size + 0xFFFu) & ~0xFFFu;", src)
        # before the heap takes the reservation
        self.assertLess(i, src.index('uint32_t xbox_va = xbox_HeapAlloc(size, 4096);', i - 2000))

    def test_policy_off_by_default_in_the_runtime(self):
        src = (KERNEL / 'xbox_memory_layout.c').read_text(encoding='utf-8')
        body = src[src.index('int xbox_HeapRefuseSegment('):]
        body = body[:body.index('\nHANDLE xbox_GetMappingHandle')]
        self.assertRegex(body, r'if \(!g_seg_nsites \|\| size <= g_seg_floor \|\| !xbox_HeapReclaimEnabled\(\)\)\s+return 0;')
        self.assertIn('g_seg_sites[i] == caller', body)
        self.assertIn('xbox_segment_should_refuse(size, largest, g_seg_margin, g_seg_floor)', body)

    def test_level_hooks_report_the_heap(self):
        src = (SRC / 'game' / 'src' / 'scenario' / 'ma2_scenario.c').read_text(encoding='utf-8')
        self.assertIn('xbox_HeapReport("level unload");', src)
        self.assertRegex(src, r'snprintf\(what, sizeof what, "level load %s"')


class HeapSegmentC(test_snd_122.CUnitTests):
    def test_heap_segment(self):
        self.c_test('heap_segment_test')

    # the inherited audio tests run in test_snd_122
    test_dsp_native = None
    test_apu_frame_capture = None


if __name__ == '__main__':
    unittest.main(verbosity=2)
