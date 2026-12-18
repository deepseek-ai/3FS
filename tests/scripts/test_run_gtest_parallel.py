"""Exercise JUnit reporting through the real gtest-parallel runner."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest
import xml.etree.ElementTree as ET


SCRIPT = Path(__file__).with_name("run_gtest_parallel.py")
FAKE_GTEST = r'''
import fnmatch
import os
import sys
import time

tests = ["First.Pass", "Second.Pass", "First.Fail", "First.Crash",
         "First.Hang", "First.DISABLED_Pass"]
pattern = next((arg.split("=", 1)[1] for arg in sys.argv
                if arg.startswith("--gtest_filter=")), "*")
tests = [name for name in tests if fnmatch.fnmatchcase(name, pattern)]
if "--gtest_also_run_disabled_tests" not in sys.argv:
    tests = [name for name in tests if "DISABLED_" not in name]
if "--gtest_list_tests" in sys.argv:
    for name in tests:
        suite, case = name.split(".")
        print(suite + ".\n  " + case)
    sys.exit(0)
assert len(tests) == 1, tests
name = tests[0]
print("Running " + name, flush=True)
if name.endswith("Hang"):
    time.sleep(30)
if name.endswith("Crash"):
    os._exit(3)
sys.exit(1 if name.endswith("Fail") else 0)
'''


class ParallelReportTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.binary = self.directory / "fake_gtest"
        self.binary.write_text("#!" + sys.executable + "\n" + textwrap.dedent(FAKE_GTEST))
        self.binary.chmod(0o755)
        self.report = self.directory / "report.xml"

    def run_tests(self, pattern, *options):
        completed = subprocess.run([
            sys.executable, str(SCRIPT), str(self.report), "--workers=4",
            "--serialize_test_cases", "--output_dir=" + str(self.directory),
            "--gtest_filter=" + pattern, *options, str(self.binary),
        ], env={**os.environ, "XDG_CACHE_HOME": str(self.directory)},
            capture_output=True, text=True, timeout=15)
        self.assertTrue(self.report.exists(), completed.stdout + completed.stderr)
        suite = ET.parse(self.report).getroot().find("testsuite")
        return completed, suite

    def test_parallel_results_are_all_reported(self):
        completed, suite = self.run_tests("*.Pass")
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        self.assertEqual(suite.get("tests"), "2")
        self.assertEqual(suite.get("failures"), "0")
        self.assertEqual({case.get("classname") for case in suite}, {"First", "Second"})

    def test_failure_and_crash_preserve_exit_status_and_logs(self):
        for name in ("Fail", "Crash"):
            with self.subTest(name=name):
                completed, suite = self.run_tests("*." + name)
                self.assertNotEqual(completed.returncode, 0)
                self.assertEqual(suite.get("failures"), "1")
                self.assertEqual(suite.find("testcase/failure").get("type"), "FAIL")
                logs = list((self.directory / "gtest-parallel-logs/failed").glob("*.log"))
                self.assertEqual(len(logs), 1)
                self.assertIn("Running First." + name, logs[0].read_text())

    def test_global_timeout_is_reported_without_gtest_xml(self):
        completed, suite = self.run_tests("*.Hang", "--timeout=1")
        self.assertNotEqual(completed.returncode, 0)
        self.assertEqual(suite.get("tests"), "1")
        self.assertEqual(suite.get("failures"), "1")
        self.assertEqual(suite.find("testcase/failure").get("type"), "TIMEOUT")

    def test_repetitions_have_unique_names(self):
        completed, suite = self.run_tests("*.Pass", "--repeat=3")
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        names = {(case.get("classname"), case.get("name")) for case in suite}
        self.assertEqual(suite.get("tests"), "6")
        self.assertEqual(len(names), 6)

    def test_disabled_tests_are_selected_by_runner(self):
        completed, suite = self.run_tests("*.DISABLED_*", "--gtest_also_run_disabled_tests")
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        self.assertEqual(suite.get("tests"), "1")
        self.assertEqual(suite.find("testcase").get("name"), "DISABLED_Pass")

    def test_discovery_failure_replaces_stale_report(self):
        self.report.write_text("stale report")
        self.binary.write_text("#!" + sys.executable + "\nimport sys\nsys.exit(2)\n")
        completed, suite = self.run_tests("*")
        self.assertNotEqual(completed.returncode, 0)
        self.assertEqual(suite.get("failures"), "1")
        self.assertEqual(suite.find("testcase").get("name"), "runner")


if __name__ == "__main__":
    unittest.main()
