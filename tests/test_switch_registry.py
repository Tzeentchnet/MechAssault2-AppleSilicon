"""Tests for tools/switch_registry.py and tools/switches.json.

    py -3.13 tests/test_switch_registry.py
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "tools" / "switch_registry.py"


def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
    )


def make_entry(name: str, file_loc: str) -> dict[str, object]:
    return {
        "name": name,
        "files": [file_loc],
        "default": "0",
        "purpose": f"Test switch {name}.",
        "area": "debug",
        "kind": "debug",
        "review": False,
    }


class SwitchRegistryTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="ma2-switch-reg-"))
        self.src_dir = self.tmp / "kit" / "source" / "game" / "src"
        self.src_dir.mkdir(parents=True)
        self.reg_path = self.tmp / "tools" / "switches.json"
        self.reg_path.parent.mkdir(parents=True)

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _write_registry(self, entries: list[dict[str, object]]) -> None:
        payload = {"switches": entries, "unresolved": []}
        self.reg_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    def test_added_switch_fails_check(self) -> None:
        sample = self.src_dir / "sample.c"
        sample.write_text(
            '#include <stdlib.h>\nint f(void) { return getenv("RECOMP_KNOWN") != 0; }\n',
            encoding="utf-8",
        )
        self._write_registry([make_entry("RECOMP_KNOWN", "kit/source/game/src/sample.c:2")])

        ok = run_cli("check", "--root", str(self.tmp), "--registry", str(self.reg_path))
        self.assertEqual(ok.returncode, 0, ok.stderr + ok.stdout)

        # Add an unregistered switch and verify check fails and names it.
        sample.write_text(
            '#include <stdlib.h>\n'
            'int f(void) { return getenv("RECOMP_KNOWN") != 0 || getenv("RECOMP_ZZ_TEST") != 0; }\n',
            encoding="utf-8",
        )
        bad = run_cli("check", "--root", str(self.tmp), "--registry", str(self.reg_path))
        self.assertEqual(bad.returncode, 1, bad.stdout + bad.stderr)
        self.assertIn("RECOMP_ZZ_TEST", bad.stderr + bad.stdout)

    def test_stale_switch_fails_check(self) -> None:
        sample = self.src_dir / "sample.c"
        sample.write_text(
            '#include <stdlib.h>\nint f(void) { return getenv("RECOMP_KNOWN") != 0; }\n',
            encoding="utf-8",
        )
        self._write_registry([
            make_entry("RECOMP_KNOWN", "kit/source/game/src/sample.c:2"),
            make_entry("RECOMP_STALE_SWITCH", "kit/source/game/src/old.c:10"),
        ])

        bad = run_cli("check", "--root", str(self.tmp), "--registry", str(self.reg_path))
        self.assertEqual(bad.returncode, 1, bad.stdout + bad.stderr)
        self.assertIn("RECOMP_STALE_SWITCH", bad.stderr + bad.stdout)

    def test_scan_write_discovers_helpers_and_passes_check(self) -> None:
        sample = self.src_dir / "helper_demo.c"
        sample.write_text(
            '#include <stdlib.h>\n'
            'static int my_flag(const char *k) { const char *v = getenv(k); return v && *v; }\n'
            'int run(void) { return my_flag("RECOMP_CUSTOM_HELPER") + (getenv("RECOMP_DIRECT") != 0); }\n',
            encoding="utf-8",
        )
        res = run_cli("scan", "--root", str(self.tmp), "--registry", str(self.reg_path), "--write")
        self.assertEqual(res.returncode, 0, res.stderr + res.stdout)

        data = json.loads(self.reg_path.read_text(encoding="utf-8"))
        names = {e["name"] for e in data["switches"]}
        self.assertEqual(names, {"RECOMP_CUSTOM_HELPER", "RECOMP_DIRECT"})

        chk = run_cli("check", "--root", str(self.tmp), "--registry", str(self.reg_path))
        self.assertEqual(chk.returncode, 0, chk.stderr + chk.stdout)

    def test_shared_c7_module_fails_check(self) -> None:
        # Two switches on one c7_on module name: whichever is read first decides both, so the check must fail.
        (self.src_dir / "bots.c").write_text(
            'int a(void) { return c7_on("spots", "RECOMP_TEST_SPOTS_A", "SpotsA", 1); }\n'
            'int b(void) { return c7_on("spots", "RECOMP_TEST_SPOTS_B", "SpotsB", 1); }\n'
            'int c(void) { return c7_on("other", "RECOMP_TEST_OTHER", "Other", 1); }\n',
            encoding="utf-8",
        )
        scan = run_cli("scan", "--root", str(self.tmp), "--registry", str(self.reg_path), "--write")
        self.assertEqual(scan.returncode, 0, scan.stderr + scan.stdout)
        chk = run_cli("check", "--root", str(self.tmp), "--registry", str(self.reg_path))
        self.assertNotEqual(chk.returncode, 0, chk.stdout)
        self.assertIn("SHARED bot module names (1)", chk.stderr)
        self.assertIn("'spots': RECOMP_TEST_SPOTS_A, RECOMP_TEST_SPOTS_B", chk.stderr)

        (self.src_dir / "bots.c").write_text(
            'int a(void) { return c7_on("spots", "RECOMP_TEST_SPOTS_A", "SpotsA", 1); }\n'
            'int b(void) { return c7_on("spotsb", "RECOMP_TEST_SPOTS_B", "SpotsB", 1); }\n'
            'int c(void) { return c7_on("other", "RECOMP_TEST_OTHER", "Other", 1); }\n',
            encoding="utf-8",
        )
        chk = run_cli("check", "--root", str(self.tmp), "--registry", str(self.reg_path))
        self.assertEqual(chk.returncode, 0, chk.stderr + chk.stdout)

    def test_real_repo_passes_check(self) -> None:
        chk = run_cli("check", "--root", str(REPO), "--registry", str(REPO / "tools" / "switches.json"))
        self.assertEqual(chk.returncode, 0, chk.stderr + chk.stdout)
        self.assertIn("OK", chk.stdout)


if __name__ == "__main__":
    unittest.main()
