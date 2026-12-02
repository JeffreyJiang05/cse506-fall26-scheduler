#!/usr/bin/env bash
set -euo pipefail

# Evaluates scx_grid vs Linux EEVDF across increasing schbench worker counts.

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

sudo -v

# =================== CONFIGURATION =================== #
NR_CPUS="$(nproc)"

M_THREADS="$NR_CPUS"   # -m: message threads (default: number of CPU cores)
START_WORKERS=1        # -t starting value (workers per message thread)
END_WORKERS=4          # -t ending value
STEP_WORKERS=1         # step increase for -t (default: 1)
CACHE_FOOTPRINT=256    # -F: cache footprint in KB
OPERATIONS=5           # -n: think-time operations
RUNTIME=30             # -r: runtime in seconds
WARMUP=5               # -w: warmup time in seconds
COOL_DOWN_SEC=30       # minimum cool-down between successive runs

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/schbench"
EEVDF_OUT="$OUTPUT_DIR/EEVDF.out"
GRID_OUT="$OUTPUT_DIR/grid.out"
# ===================================================== #

cleanup() {
    stop_grid_sched
}
trap cleanup EXIT INT TERM

mkdir -p "$OUTPUT_DIR"
rm -f "$EEVDF_OUT" "$GRID_OUT"

ensure_sched_build "prod"
make -C "$REPO_ROOT/benchmarks/schbench" >/dev/null

init_schbench_out() {
    local outfile="$1"
    write_system_header "$outfile"
    {
        printf '# M_THREADS=%s, START_WORKERS=%s, END_WORKERS=%s, STEP_WORKERS=%s, CACHE_FOOTPRINT=%s, OPERATIONS=%s, RUNTIME=%s, WARMUP=%s, COOL_DOWN_SEC=%s\n' \
               "$M_THREADS" "$START_WORKERS" "$END_WORKERS" "$STEP_WORKERS" \
               "$CACHE_FOOTPRINT" "$OPERATIONS" "$RUNTIME" "$WARMUP" "$COOL_DOWN_SEC"
        printf '\n'
        printf 'nr_workers,wakeup_min,wakeup_50th,wakeup_90th,wakeup_99th,wakeup_99_9th,wakeup_max,request_min,request_50th,request_90th,request_99th,request_99_9th,request_max,rps_min,rps_20th,rps_50th,rps_90th,rps_max\n'
    } >> "$outfile"
}

append_schbench_row() {
    local json_file="$1"
    local nr_workers="$2"
    local outfile="$3"

    python3 - "$json_file" "$nr_workers" >> "$outfile" << 'PYEOF'
import json
import sys

json_path, nr_workers = sys.argv[1], sys.argv[2]
with open(json_path, "r", encoding="utf-8") as f:
    data = json.load(f)

metrics = data["int"]
cols = [
    nr_workers,
    metrics["wakeup_latency_min"],
    metrics["wakeup_latency_pct50.0"],
    metrics["wakeup_latency_pct90.0"],
    metrics["wakeup_latency_pct99.0"],
    metrics["wakeup_latency_pct99.9"],
    metrics["wakeup_latency_max"],
    metrics["request_latency_min"],
    metrics["request_latency_pct50.0"],
    metrics["request_latency_pct90.0"],
    metrics["request_latency_pct99.0"],
    metrics["request_latency_pct99.9"],
    metrics["request_latency_max"],
    metrics["rps_min"],
    metrics["rps_pct20.0"],
    metrics["rps_pct50.0"],
    metrics["rps_pct90.0"],
    metrics["rps_max"],
]
print(",".join(str(x) for x in cols))
PYEOF
}

run_schbench_sweep() {
    local label="$1"
    local outfile="$2"
    local tmp_json
    tmp_json="$(mktemp /tmp/schbench_XXXXXX.json)"

    init_schbench_out "$outfile"

    for ((t = START_WORKERS; t <= END_WORKERS; t += STEP_WORKERS)); do
        echo "[*] [$label] Running schbench: -m $M_THREADS -t $t -F $CACHE_FOOTPRINT -n $OPERATIONS -r $RUNTIME -w $WARMUP"
        "$REPO_ROOT/benchmarks/schbench/schbench" \
            -m "$M_THREADS" -t "$t" -F "$CACHE_FOOTPRINT" -n "$OPERATIONS" \
            -r "$RUNTIME" -w "$WARMUP" -j "$tmp_json" >/dev/null

        append_schbench_row "$tmp_json" "$t" "$outfile"

        echo "[*] [$label] Cooling down for ${COOL_DOWN_SEC}s..."
        sleep "$COOL_DOWN_SEC"
    done

    rm -f "$tmp_json"
}

# =================== 1. EEVDF BASELINE =================== #
run_schbench_sweep "EEVDF" "$EEVDF_OUT"

# =================== 2. GRID SCHEDULER =================== #
echo "[*] Launching grid_sched (prod mode)..."
start_grid_sched "" "$OUTPUT_DIR/sched.stderr.log"
run_schbench_sweep "grid" "$GRID_OUT"
stop_grid_sched

echo "[+] Done. Results written to $EEVDF_OUT and $GRID_OUT"
