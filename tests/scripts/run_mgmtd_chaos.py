#!/usr/bin/env python3
"""Run the mgmtd chaos simulation (MgmtdChaos.* in test_mgmtd) over many seeds in parallel.

test_mgmtd itself runs a few short seeds on every pipeline; this script is for the long nightly
run. Every (test, profile) combination gets its own seeds: the mixed profile exercises everything
together, focused profiles (see Rates in TestMgmtdChaos.cc) exercise one area densely. Seeds are
split into jobs run by a pool of worker processes; every failing seed is listed in summary.txt
together with the command line that replays it.
"""

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import time

VIOLATION_RE = re.compile(r"chaos seed (\d+) step (\d+): VIOLATION (.*)")
SUMMARY_RE = re.compile(r"chaos seed (\d+) steps .*")


def run_job(args, test, profile, index, seeds):
    name = f"{test}-{profile}-{index}"
    log_path = os.path.join(args.output_dir, f"{name}.log")
    xml_path = os.path.join(args.output_dir, f"{name}.xml")
    env = dict(os.environ)
    env["MGMTD_CHAOS_SEEDS"] = ",".join(str(s) for s in seeds)
    env["MGMTD_CHAOS_STEPS"] = str(args.steps)
    env["MGMTD_CHAOS_PROFILE"] = profile
    cmd = [args.binary, f"--gtest_filter=MgmtdChaos.{test}", f"--gtest_output=xml:{xml_path}"]
    start = time.time()
    with open(log_path, "w") as log:
        try:
            ret = subprocess.run(cmd, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            ret = "timeout"
    violations, finished = [], 0
    with open(log_path, errors="replace") as log:
        for line in log:
            if m := VIOLATION_RE.search(line):
                violations.append((int(m.group(1)), int(m.group(2)), m.group(3)))
            elif SUMMARY_RE.search(line):
                finished += 1
    return test, profile, name, seeds, ret, violations, finished, time.time() - start, log_path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, help="path to test_mgmtd")
    parser.add_argument("--output_dir", required=True)
    parser.add_argument("--parallel", type=int, default=32, help="worker processes")
    parser.add_argument("--seeds", type=int, default=64, help="seeds per (test, profile)")
    parser.add_argument("--seeds_per_job", type=int, default=4)
    parser.add_argument("--steps", type=int, default=1500)
    parser.add_argument("--seed_base", type=int, default=None, help="first seed; defaults to CI_PIPELINE_ID * 100000")
    parser.add_argument("--tests", default="BoundedSkew,WildSkew")
    parser.add_argument("--profiles", default="mixed,routing,admin,replace,failover,chains,ec",
                        help="profiles for BoundedSkew")
    parser.add_argument("--wild_profiles", default="mixed", help="profiles for WildSkew")
    parser.add_argument("--timeout", type=int, default=3 * 3600, help="per job, seconds")
    args = parser.parse_args()

    os.makedirs(args.output_dir, exist_ok=True)
    seed_base = args.seed_base
    if seed_base is None:
        seed_base = int(os.environ.get("CI_PIPELINE_ID", "1")) * 100000

    jobs = []
    next_seed = seed_base
    for test in args.tests.split(","):
        profiles = args.wild_profiles if test == "WildSkew" else args.profiles
        for profile in profiles.split(","):
            for index, first in enumerate(range(next_seed, next_seed + args.seeds, args.seeds_per_job)):
                seeds = list(range(first, min(first + args.seeds_per_job, next_seed + args.seeds)))
                jobs.append((test, profile, index, seeds))
            next_seed += args.seeds
    print(f"seeds {seed_base}..{next_seed - 1}, {args.steps} steps, {len(jobs)} jobs, {args.parallel} parallel",
          flush=True)

    failed = False
    lines = []
    total_finished = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.parallel) as pool:
        futures = [pool.submit(run_job, args, *job) for job in jobs]
        for fut in concurrent.futures.as_completed(futures):
            test, profile, name, seeds, ret, violations, finished, elapsed, log_path = fut.result()
            total_finished += finished
            status = "ok" if ret == 0 and not violations else "FAILED"
            print(f"{name}: seeds {seeds[0]}..{seeds[-1]} exit={ret} finished={finished}/{len(seeds)} "
                  f"violations={len(violations)} {elapsed:.0f}s {status}", flush=True)
            if status == "ok":
                continue
            failed = True
            lines.append(f"{name} exit={ret} log={log_path}")
            failing_seeds = sorted({v[0] for v in violations})
            for seed, step, what in violations[:20]:
                lines.append(f"  seed {seed} step {step}: {what}")
            for seed in failing_seeds:
                lines.append(f"  replay: MGMTD_CHAOS_PROFILE={profile} MGMTD_CHAOS_SEEDS={seed} "
                             f"MGMTD_CHAOS_STEPS={args.steps} test_mgmtd --gtest_filter=MgmtdChaos.{test}")
            if ret != 0 and not violations:
                lines.append(f"  no violation recorded (crash, FATAL or timeout); see the log")

    summary = os.path.join(args.output_dir, "summary.txt")
    with open(summary, "w") as f:
        f.write(f"seeds {seed_base}..{next_seed - 1}, steps {args.steps}, finished {total_finished}\n")
        f.write("\n".join(lines) + "\n")
    print(open(summary).read())
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
