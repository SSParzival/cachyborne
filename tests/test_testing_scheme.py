"""Regression tests for the repository's pinned testing scheme and optimization contracts."""

import configparser
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class TestingSchemeTests(unittest.TestCase):
    def test_pytest_ini_pins_collection_to_tests_and_excludes_build_trees(self):
        cfg_path = ROOT / "pytest.ini"
        self.assertTrue(cfg_path.is_file(), "pytest.ini must be pinned in the repo root")
        parser = configparser.ConfigParser()
        parser.read(cfg_path, encoding="utf-8")
        self.assertIn("pytest", parser)
        self.assertEqual(parser["pytest"].get("testpaths"), "tests")
        excluded = set(parser["pytest"].get("norecursedirs", "").split())
        for folder in ("out", "local", "CUSA03173", "third_party", "gpu/third_party"):
            self.assertIn(folder, excluded)

    def test_check_all_script_supports_tiered_modes_and_valid_syntax(self):
        script = ROOT / "scripts" / "check-all.sh"
        res = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        help_res = subprocess.run(["bash", str(script), "--help"], capture_output=True, text=True)
        self.assertEqual(help_res.returncode, 0, help_res.stderr)
        for token in ("--fast", "--native", "--full", "pytest -v"):
            self.assertIn(token, help_res.stdout)
        bad_res = subprocess.run(["bash", str(script), "--bogus"], capture_output=True, text=True)
        self.assertEqual(bad_res.returncode, 2)

    def test_cmake_registers_new_regression_targets_and_plugin_host_skip_code(self):
        cmake = (ROOT / "gpu" / "CMakeLists.txt").read_text(encoding="utf-8")
        for target in ("subresource-clamp-test", "anti-lag-guard-test"):
            self.assertIn(f"add_executable({target}", cmake)
            self.assertIn(target, cmake.split("list(APPEND CACHYBORNE_TEST_TARGETS")[-1])
        self.assertIn("set_tests_properties(plugin-host-test PROPERTIES SKIP_RETURN_CODE 77)", cmake)

    def test_build_script_runs_heap_commit_leak_and_file_concurrency_tests(self):
        build_sh = (ROOT / "build.sh").read_text(encoding="utf-8")
        self.assertIn("tests/test_heap_commit_leak.c", build_sh)
        self.assertIn("out/heap-commit-leak-test", build_sh)
        self.assertIn("tests/test_file_concurrency.c", build_sh)
        self.assertIn("out/file-concurrency-test", build_sh)

    def test_clang_llvm_pgo_and_clean_build_contracts(self):
        build_sh = (ROOT / "build.sh").read_text(encoding="utf-8")
        cmake = (ROOT / "gpu" / "CMakeLists.txt").read_text(encoding="utf-8")
        bbgpu = (ROOT / "gpu" / "shim" / "bbgpu.cpp").read_text(encoding="utf-8")
        affinity = (ROOT / "src" / "cachy_affinity.h").read_text(encoding="utf-8")
        self.assertIn("--clean-build", build_sh)
        self.assertIn("rmdir pgo", build_sh)
        self.assertIn("LLVM_PROFILE_FILE=/dev/null out/runtime-test", build_sh)
        self.assertIn("-fprofile-generate=", build_sh)
        self.assertIn("-fprofile-use=", build_sh)
        self.assertIn("BB_PGO_GENERATE;BB_PGO_CLANG", cmake)
        self.assertIn("-Wno-backend-plugin", cmake)
        self.assertIn("add_link_options(-fprofile-use=${pgo_data} -Wno-backend-plugin)", cmake)
        self.assertIn("g_pgo_flush_mutex", bbgpu)
        self.assertIn("g_pgo_exiting", bbgpu)
        self.assertIn("BbThreads::MakeBackground()", bbgpu)
        self.assertIn('strstr(name, "bb:pgo")', affinity)
        # Bogus / GCC PGO modes must be rejected before invoking CMake.
        bad = subprocess.run(
            ["bash", str(ROOT / "build.sh")],
            env={"PATH": "/usr/bin:/bin", "BB_PGO": "gcc"},
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("Unsupported BB_PGO", bad.stderr)
        # BB_PGO=use without a merged profile must fail fast before CMake.
        pgo_data = ROOT / "pgo" / "cachyborne.profdata"
        if not pgo_data.exists():
            missing = subprocess.run(
                ["bash", str(ROOT / "build.sh")],
                env={"PATH": "/usr/bin:/bin", "BB_PGO": "use"},
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(missing.returncode, 0)
            self.assertIn("BB_PGO=use requires", missing.stderr)

    def test_optimization_roadmap_doc_present_and_structured(self):
        doc = ROOT / "docs" / "OPTIMIZATION_ROADMAP_2026.md"
        self.assertTrue(doc.is_file())
        text = doc.read_text(encoding="utf-8")
        for heading in (
            "i5-14600KF",
            "RX 9070 XT",
            "bbhost",
            "LanternEngine",
            "pytest -v",
            "Pendientes",
        ):
            self.assertIn(heading, text)


if __name__ == "__main__":
    unittest.main()
