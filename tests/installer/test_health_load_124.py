"""1.2.4: the audio load on the [HEALTH] line (aud= vp= vmax= nat=), report MA2-ED2Q6O.

Checks the runtime writes the fields behind [Audio] HealthLoad / RECOMP_HEALTH_LOAD, after everything 1.2.3 wrote, and builds +
runs tests/game/apu_health_load_test.c when the MSVC x64 tools are found (else that test is skipped).
"""
import json, sys, unittest
from pathlib import Path
sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
import isolate                                             # noqa: E402,F401  (first, before any installer import)

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
APU = REPO / 'kit' / 'source' / 'runtime' / 'src' / 'apu'
sys.path.insert(0, str(HERE))
import test_power_118                                                     # noqa: E402  (c_test: build + run one C unit test)


class HealthLoad(unittest.TestCase):
    def test_fields_come_last_and_have_a_switch(self):
        core = (APU / 'apu_core.c').read_text(encoding='utf-8')
        self.assertIn('nvs=%ld %s%s",', core)                              # after pmode/pplan/mhz: older readers see the same start
        self.assertIn('xbox_nvs_unhandled_repeats(), power, load_s);', core)
        self.assertIn('pc_switch("RECOMP_HEALTH_LOAD","Audio","HealthLoad",1)', (APU / 'apu_dsp_runtime.c').read_text(encoding='utf-8'))
        (APU / 'apu_health_load.h').read_bytes().decode('ascii')
        names = {s['name']: s for s in json.loads((REPO / 'tools' / 'switches.json').read_text(encoding='utf-8'))['switches']}
        self.assertEqual(names['RECOMP_HEALTH_LOAD']['default'], '1')

    def test_c_unit_test(self):
        test_power_118.PowerThrottle.c_test(self, 'apu_health_load_test')


if __name__ == '__main__':
    unittest.main(verbosity=2)
