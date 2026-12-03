#!/usr/bin/env bash
set -euo pipefail

# Evaluates scx_grid vs Linux EEVDF on low-latency, long-running futex-synchronized
# compute workers (-c) competing against continuous background batch threads (-b).

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

sudo -v

# =================== CONFIGURATION =================== #
NR_CPUS="$(nproc)"

BATCH_WORKERS="$NR_CPUS"            # -b: background batch contention threads
SLEEPY_WORKERS=0                    # -s: sleepy background threads
COMPUTE_OPS=20000                   # -w: operations per CLWorker burst (long bursts)
ITERATIONS=500                      # -i: signaling cycles per trial
PERIOD_MS=10                        # -p: signaling period (ms)
START_CL=1                          # -c starting value (CL workers)
END_CL=4                            # -c ending value
STEP_CL=1                           # step increase for -c
TRIALS=3                            # repetitions per -c value to average
COOL_DOWN_SEC=10                    # minimum cool-down between successive runs

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/low_lat_long"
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
make -C "$REPO_ROOT/benchmarks/synthetic" >/dev/null

CONFIG_LINE="$(printf '# BATCH_WORKERS=%s, SLEEPY_WORKERS=%s, COMPUTE_OPS=%s, ITERATIONS=%s, PERIOD_MS=%s, START_CL=%s, END_CL=%s, STEP_CL=%s, TRIALS=%s, COOL_DOWN_SEC=%s' \
    "$BATCH_WORKERS" "$SLEEPY_WORKERS" "$COMPUTE_OPS" "$ITERATIONS" "$PERIOD_MS" \
    "$START_CL" "$END_CL" "$STEP_CL" "$TRIALS" "$COOL_DOWN_SEC")"
CSV_HEADER="nr_cl_workers,avg_min_us,avg_mean_us,avg_p50_us,avg_p95_us,avg_p99_us,avg_max_us,avg_mops"
FIXED_ARGS=(-b "$BATCH_WORKERS" -s "$SLEEPY_WORKERS" -w "$COMPUTE_OPS" -i "$ITERATIONS" -p "$PERIOD_MS")

# =================== 1. EEVDF BASELINE =================== #
run_synthetic_sweep "EEVDF" "$EEVDF_OUT" "$CONFIG_LINE" "$CSV_HEADER" \
    -c "$START_CL" "$END_CL" "$STEP_CL" "$TRIALS" "$COOL_DOWN_SEC" "latency_first" "${FIXED_ARGS[@]}"

# =================== 2. GRID SCHEDULER =================== #
echo "[*] Launching grid_sched (prod mode)..."
start_grid_sched "" "$OUTPUT_DIR/sched.stderr.log"
run_synthetic_sweep "grid" "$GRID_OUT" "$CONFIG_LINE" "$CSV_HEADER" \
    -c "$START_CL" "$END_CL" "$STEP_CL" "$TRIALS" "$COOL_DOWN_SEC" "latency_first" "${FIXED_ARGS[@]}"
stop_grid_sched

echo "[+] Done. Results written to $EEVDF_OUT and $GRID_OUT"
