#!/usr/bin/env python3
"""Compare every simulated deadline and common counter with Stage 2/4."""
import argparse
import filecmp
import os
from pathlib import Path
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REFERENCE = "ff84ab5f260265500e21b77dd629e4b4069e76a0"


def build(tree, exe, *extra):
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-pthread",
                    "-Isrc/ftl", "-Itests", "src/ftl/model.c", "src/ftl/cache.c",
                    "src/ftl/event.c", ROOT / "tests/event_replay.c", *extra, "-o", exe],
                   cwd=tree, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repeat", type=int, default=1)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        archive = subprocess.check_output(["git", "archive", "--format=tar", REFERENCE,
                                           "src/ftl", "tests/ftl_test_compat.h"], cwd=ROOT)
        subprocess.run(["tar", "-xf", "-", "-C", d], input=archive, check=True)
        build(d, d / "old")
        build(ROOT, d / "new", "-DOPT_STATS")
        runs = {}
        for i in range(args.repeat):
            for version in ("old", "new"):
                output = d / version
                rows = subprocess.check_output([output, output.with_suffix(".bin")],
                                               text=True, timeout=180)
                for line in rows.splitlines():
                    policy, window, model, wall, *checks = line.split(",")
                    row = runs.setdefault((policy, window, model), {"old": [], "new": []})
                    row[version].append(float(wall))
                    if checks:
                        row["checks"] = checks
            if not filecmp.cmp(d / "old.bin", d / "new.bin", shallow=False):
                raise SystemExit(f"Simulated deadlines or counters differ on run {i + 1}")
    print("PASS: 9 random and 192 mixed traces per run")
    print("policy,window,model_MIOPS,old_MIOPS,new_MIOPS,speedup,issue_per_io,ready_per_io,gap_per_io")
    for key, row in runs.items():
        old, new = (statistics.median(row[v]) for v in ("old", "new"))
        print(*key, old, new, round(new / old, 2), *row["checks"], sep=",")


if __name__ == "__main__":
    main()
