#!/usr/bin/env python3
"""Compare Opt2 paths with ff84ab5/e878e23 controls request by request.

The driver always explicitly enables the tested Opt2 option. Channel-local
runs use a no-cache mixed trace and mask only the aggregate pending/active
peak, which depends on when partitioned owners commit their statistics.
"""
import argparse
import filecmp
import os
from pathlib import Path
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
OLD = "ff84ab5f260265500e21b77dd629e4b4069e76a0"
CONTROL = "e878e234de0544f0aa6e937fa0487e85ed092a51"

# name -> (build flags, comparison control)
VARIANTS = {
    "new": ([], "control"),
    "fastpath": (["-DOPT2_FASTPATH"], "control"),
    "batch": (["-DOPT2_BATCH"], "control"),
    "pcie_batch": (["-DOPT2_PCIE_BATCH"], "control"),
    "local": (["-DOPT2_LOCAL"], "local"),
    "local_fastpath": (["-DOPT2_LOCAL", "-DOPT2_FASTPATH"], "local"),
    "local_batch": (["-DOPT2_LOCAL", "-DOPT2_BATCH"], "local"),
    "local_pcie_batch": (["-DOPT2_LOCAL", "-DOPT2_PCIE_BATCH"], "local"),
    "local_all": (["-DOPT2_LOCAL", "-DOPT2_FASTPATH", "-DOPT2_BATCH",
                   "-DOPT2_PCIE_BATCH"], "local"),
}


def build(tree, exe, *extra, have_options=False, stats=False):
    flags = list(extra)
    if have_options:
        flags.append("-DOPT2_HAVE_OPTIONS")
    if stats:
        flags.append("-DOPT2_STATS")
    if "-DOPT2_LOCAL" in extra:
        flags.append("-DOPT2_IGNORE_PEAKS")
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-pthread",
                    "-Isrc/ftl", "-Itests", "src/ftl/model.c", "src/ftl/cache.c",
                    "src/ftl/event.c", ROOT / "tests/event_replay.c", *flags,
                    "-o", exe], cwd=tree, check=True)


def export(ref, target):
    archive = subprocess.check_output(["git", "archive", "--format=tar", ref,
                                       "src/ftl", "tests/ftl_test_compat.h"], cwd=ROOT)
    subprocess.run(["tar", "-xf", "-", "-C", target], input=archive, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repeat", type=int, default=1)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        old_tree, ctrl_tree = d / "old", d / "control"
        old_tree.mkdir()
        ctrl_tree.mkdir()
        export(OLD, old_tree)
        export(CONTROL, ctrl_tree)
        build(old_tree, d / "old.bin")
        build(ctrl_tree, d / "control.bin")
        build(ctrl_tree, d / "control_local.bin", "-DOPT2_LOCAL")
        binaries = {}
        for name, (flags, _) in VARIANTS.items():
            exe = d / (name + ".bin")
            build(ROOT, exe, *flags, have_options=True, stats=True)
            binaries[name] = exe
        runs = {name: {} for name in VARIANTS}
        for i in range(args.repeat):
            outputs = {}
            for label, exe in (("old", d / "old.bin"),
                               ("control", d / "control.bin"),
                               ("control_local", d / "control_local.bin")):
                out = d / f"{label}.{i}.dat"
                subprocess.run([exe, out], check=True, timeout=180,
                               stdout=subprocess.DEVNULL)
                outputs[label] = out
            for name, (_, control) in VARIANTS.items():
                out = d / f"{name}.{i}.dat"
                stdout = subprocess.check_output([binaries[name], out], text=True,
                                                 timeout=180)
                outputs[name] = out
                if not filecmp.cmp(outputs[control], out, shallow=False):
                    raise SystemExit(f"FAIL: {name} differs from {control} on run {i + 1}")
                if name == "new" and not filecmp.cmp(outputs["old"], out, shallow=False):
                    raise SystemExit(f"FAIL: new default differs from ff84ab5 on run {i + 1}")
                for line in stdout.splitlines():
                    row = line.split(",")
                    if len(row) < 4:
                        continue
                    key = (row[0], int(row[1]))
                    store = runs[name].setdefault(key, [])
                    store.append(float(row[3]))
                    if len(row) >= 7:
                        runs[name].setdefault(("_hits",) + key, []).append(
                            (float(row[4]), float(row[5]), float(row[6])))
    print("PASS: Opt2 controls and all explicit paths match request-for-request")
    print("variant,policy,window,MIOPS_median,fastpath_io,lookup_batch_io,max_lookup_depth")
    for name in VARIANTS:
        for key, values in sorted(runs[name].items(), key=lambda item: str(item[0])):
            if key[0] == "_hits":
                continue
            hits = runs[name].get(("_hits",) + key, [(0.0, 0.0, 0.0)])
            h = hits[len(hits) // 2]
            print(name, key[0], key[1], f"{statistics.median(values):.4f}",
                  f"{h[0]:.3f}", f"{h[1]:.3f}", f"{h[2]:.0f}", sep=",")


if __name__ == "__main__":
    main()
