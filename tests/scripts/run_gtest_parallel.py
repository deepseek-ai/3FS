#!/usr/bin/env python3
"""Run gtest-parallel and turn its aggregate results into a JUnit report.

Usage: run_gtest_parallel.py REPORT.xml [gtest-parallel arguments]

Do not pass --gtest_output: individual test processes would overwrite it.
The runner's JSON also records crashes and timeouts that cannot emit GTest XML.
"""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


def test_results(node, path=()):
    if "actual" in node:
        yield path, node
    else:
        for name, child in sorted(node.items()):
            yield from test_results(child, path + (name,))


def write_report(results, destination, returncode):
    suite = ET.Element("testsuite", name=destination.stem)
    failures = 0
    duration = 0.0
    for path, result in test_results(results["tests"]):
        outcomes = result["actual"].split()
        times = result["times"]
        if len(outcomes) != len(times):
            raise ValueError("Mismatched outcomes and runtimes for " + ".".join(path))
        for index, (outcome, runtime) in enumerate(zip(outcomes, times), 1):
            # JUnit report viewers may deduplicate cases with identical class and test names.
            name = path[-1]
            if len(outcomes) > 1:
                name += " [run {}]".format(index)
            case = ET.SubElement(suite, "testcase", classname=".".join(path[:-1]),
                                 name=name, time=str(runtime))
            duration += runtime
            if outcome != "PASS":
                failures += 1
                message = "gtest-parallel reported {} after {} seconds".format(outcome, runtime)
                ET.SubElement(case, "failure", type=outcome, message=message).text = (
                    message + ". See the job log and gtest-parallel-logs artifacts for test output."
                )

    # A runner failure before any failing case is recorded must not look green.
    if returncode and not failures:
        case = ET.SubElement(suite, "testcase", classname="gtest-parallel", name="runner", time="0")
        ET.SubElement(case, "failure", message="Runner exited with code {}".format(returncode))
        failures += 1
    suite.set("tests", str(len(suite)))
    suite.set("failures", str(failures))
    suite.set("errors", "0")
    suite.set("time", str(duration))
    root = ET.Element("testsuites")
    root.append(suite)
    ET.ElementTree(root).write(destination, encoding="utf-8", xml_declaration=True)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    destination = Path(sys.argv[1])
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.unlink(missing_ok=True)
    runner = Path(__file__).resolve().parents[2] / "third_party/gtest-parallel/gtest-parallel"
    with tempfile.TemporaryDirectory(prefix="gtest-parallel-results-") as directory:
        results_file = Path(directory) / "results.json"
        completed = subprocess.run([
            sys.executable, str(runner), "--dump_json_test_results=" + str(results_file), *sys.argv[2:]
        ])
        # Discovery/startup failures can leave an empty or missing JSON file.
        try:
            results = json.loads(results_file.read_text())
        except (OSError, ValueError) as error:
            print("Cannot read gtest-parallel results: {}".format(error), file=sys.stderr)
            write_report({"tests": {}}, destination, completed.returncode or 1)
            return completed.returncode or 1
        write_report(results, destination, completed.returncode)
        return completed.returncode


if __name__ == "__main__":
    sys.exit(main())
