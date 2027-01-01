#!/usr/bin/env python3
"""check_deps.py CMake 链接方向守卫的单元测试。"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from check_deps import scan_cmake_links  # noqa: E402


class CMakeLinkGuardTest(unittest.TestCase):
    def test_core_may_not_link_assembly(self):
        cmake = ROOT / "cmake" / "gb_targets.cmake"
        content = cmake.read_text(encoding="utf-8")
        self.assertIn("target_link_libraries(${_core}", content)
        self.assertEqual(scan_cmake_links([cmake]), [])

    def test_detects_upward_link_from_fixture(self):
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / "check_deps_fixture.cmake"
            fixture.write_text(
                "target_link_libraries(gb_base PUBLIC gb_runtime)\n"
                "target_link_libraries(${_core} PUBLIC gb_assembly)\n",
                encoding="utf-8",
            )
            violations = scan_cmake_links([fixture])
            self.assertEqual(len(violations), 2)
            self.assertTrue(any("gb_base -> gb_runtime" in v for v in violations))
            self.assertTrue(any("gb_server_*_core -> gb_assembly" in v for v in violations))


if __name__ == "__main__":
    unittest.main()
