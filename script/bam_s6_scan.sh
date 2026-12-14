#!/usr/bin/env bash
# Run from a user shell, using the already bound 512 B single-DSA instance.
set -euo pipefail
cd "$(dirname "$0")/.."
phase=${1:?expected verify, check, coarse, fine, busy or pack}
out=${2:?expected output directory}
if [[ $phase == pack ]]; then
    tar -czf "$out.tar.gz" -C "$(dirname "$out")" "$(basename "$out")"
    tar -tzf "$out.tar.gz" >/dev/null
    sha256sum "$out.tar.gz"
    exit
fi
device=${3:?expected libnvm device}
bdf=${4:?expected SwarmIO BDF}
base=bam/build-study-baseline-off/bin/nvm-block-bench
async=bam/build-study-async/bin/nvm-async-io-bench
wrapper=bam/benchmarks/async-io/run_throughput.py
common=(--device "$device" --bdf "$bdf" --io-bytes 512 --qps 256 --sq-batch 1 --sq-wait-us 4
        --extra-batch 64 --extra-wait-us 512)
scan=(python3 script/collect_bam_io.py "${common[@]}" --baseline "$base" --async-binary "$async"
      --queue-depth 512 --throughput-only --round-ops-down --ops-512 4194304 --controller-extra-threshold 1024)
# A second sudo would replace the original SUDO_UID used by Git for ownership checks.
run_privileged() {
    if (( EUID == 0 )); then
        "$@"
    else
        sudo "$@"
    fi
}
run_job() {
    local name=$1
    shift
    echo "== $name =="
    if [[ $phase == check || ${DRY_RUN:-0} == 1 ]]; then
        "$@" --out "$out/$name" --dry-run
        return
    fi
    run_privileged python3 - "$device" "$bdf" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, "script")
from types import SimpleNamespace
from collect_bam_io import check_study_instance
check_study_instance(SimpleNamespace(device=Path(sys.argv[1]), bdf=sys.argv[2].lower(), io_bytes=512))
p = Path("/proc/swarmio")
n = int((p/"num_sched_insts").read_text())
delay, minimum = map(int, (p/"read_times").read_text().split())
if n <= 0 or delay != 100*n:
    sys.exit(f"Expected target-miops 10, got {n} schedulers and {delay} ns")
print(f"512 B, schedulers={n}, read_sched_delay={delay}, read_min_delay={minimum}")
PY
    if [[ $phase == verify ]]; then return; fi
    run_privileged "$@" --out "$out/$name"
}
case "$phase" in
verify)
    for path in "$base" "$async"; do
        test -x "$path" || { echo "Missing $path"; exit 1; }
        grep '^BAM_IO_PROFILE:BOOL=OFF$' "$(dirname "$path")/../CMakeCache.txt"
    done
    test -r bam/build-study-baseline-off/benchmark.json
    help=$("$async" --help 2>&1 || true)
    grep -- 'controller-extra-threshold' <<<"$help"
    git -C bam log -1 --oneline
    run_privileged git -C bam rev-parse HEAD
    run_job verify
    ;;
check|coarse)
    if [[ $phase == coarse ]]; then mkdir -p "$(dirname "$out")"; mkdir "$out"; fi
    run_job warmup "${scan[@]}" --baseline-threads 16384 --async-threads 4096 --windows 8 --repeats 1
    run_job coarse "${scan[@]}" --baseline-threads "$(seq 1024 1024 32768 | paste -sd, -),40960,49152,65536" \
        --async-threads "$(seq 512 512 8192 | paste -sd, -),10240,12288,14336,16384,20480,24576,28672,32768" \
        --windows 1,4,8,16 --repeats 3
    if [[ $phase == coarse ]]; then cat "$out/coarse/peak.csv"; fi
    ;;
fine)
    python3 - "$out/coarse/throughput.csv" >"$out/fine-plan.tsv" <<'PY'
import sys,csv
with open(sys.argv[1]) as f:
    rows=list(csv.DictReader(f))
def curve(impl,w):
    return {int(r['threads']):float(r['median_logical_iops']) for r in rows
            if r['implementation']==impl and int(r['window'])==w}
base=curve('baseline',1)
target=.95*max(base.values())
def first(data,level):
    return min((t for t,y in data.items() if y>=level),default=None)
def grid(data):
    peak=max(data,key=data.get)
    selected={32768,peak}
    for level in (.95*data[peak],.99*data[peak],target):
        t=first(data,level)
        if t:
            lo=max((x for x in data if x<t),default=0)
            selected.update(range(max(64,lo),t+129,64))
    selected.update(range(max(64,peak-256),peak+257,64))
    return ','.join(str(t) for t in sorted(selected) if t<=max(data))
curves={w:curve('async',w) for w in (1,4,8,16)}
def rank(w):
    d=curves[w]
    return (first(d,target) or float('inf'),-max(d.values()))
for idx,w in enumerate(sorted(curves,key=rank)[:2]):
    print(w,grid(base) if not idx else '32768',grid(curves[w]),sep='\t')
PY
    while read -r -u 3 w bt at; do
        run_job "fine-w$w" "${scan[@]}" --baseline-threads "$bt" --async-threads "$at" --windows "$w" --repeats 7
        if [[ ${DRY_RUN:-0} != 1 ]]; then cat "$out/fine-w$w/peak.csv"; fi
    done 3< "$out/fine-plan.tsv"
    ;;
busy)
    mkdir -p "$out"
    busy_case() {
        local t=$1 w=$2 c=$3 r=$4 a=$5 mode=$6
        local flags=()
        if [[ $mode == ctrl ]]; then flags=(--controller-extra-threshold 1024); fi
        run_job "busy-t$t-w$w-c$c-r$r-a$a-$mode" python3 "$wrapper" "${common[@]}" \
            --binary "$async" --queue-depths 512 --ops 4194304 --threads "$t" --window "$w" \
            --block-threads 64 --sq-mode dedicated --cache-slots "$c" --request-slots "$r" \
            --cache-ways "$a" --repeats 5 ${flags[@]+"${flags[@]}"}
    }
    for w in 1 2 4 8; do busy_case 32768 "$w" 65536 65536 4 ctrl; done
    for w in 2 4 8 16; do busy_case "$((32768/w))" "$w" 65536 65536 4 ctrl; done
    for c in 16384 32768 65536; do busy_case 32768 8 "$c" 131072 4 ctrl; done
    for r in 16384 32768; do busy_case 32768 8 65536 "$r" 4 ctrl; done
    for a in 2 8 16; do busy_case 32768 8 65536 131072 "$a" ctrl; done
    for t in 4096 32768; do busy_case "$t" 8 65536 65536 4 qp; done
    ;;
*) echo 'Use verify, check, coarse, fine, busy or pack'; exit 1 ;;
esac
