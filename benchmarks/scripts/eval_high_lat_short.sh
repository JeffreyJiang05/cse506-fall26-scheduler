#!/usr/bin/env bash
set -euo pipefail

# Evaluates scx_grid vs Linux EEVDF on high-latency-tolerant, short-running
# nanosleep workers (-s) competing with background batch and CLWorker tasks.

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

sudo -v

# =================== CONFIGURATION =================== #
NR_CPUS="$(nproc)"

CL_WORKERS=1                        # -c: latency-sensitive compute workers
BATCH_WORKERS="$NR_CPUS"            # -b: background batch contention threads
COMPUTE_OPS=5000                    # -w: operations per CLWorker burst
ITERATIONS=500                      # -i: signaling cycles per trial
PERIOD_MS=10                        # -p: signaling period (ms)
START_SLEEPY=0                      # -s starting value (sleepy workers)
END_SLEEPY=$((NR_CPUS * 8))         # -s ending value
STEP_SLEEPY="$NR_CPUS"              # step increase for -s
TRIALS=3                            # repetitions per -s value to average
COOL_DOWN_SEC=10                    # minimum cool-down between successive runs

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/high_lat_short"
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

CONFIG_LINE="$(printf '# CL_WORKERS=%s, BATCH_WORKERS=%s, COMPUTE_OPS=%s, ITERATIONS=%s, PERIOD_MS=%s, START_SLEEPY=%s, END_SLEEPY=%s, STEP_SLEEPY=%s, TRIALS=%s, COOL_DOWN_SEC=%s' \
    "$CL_WORKERS" "$BATCH_WORKERS" "$COMPUTE_OPS" "$ITERATIONS" "$PERIOD_MS" \
    "$START_SLEEPY" "$END_SLEEPY" "$STEP_SLEEPY" "$TRIALS" "$COOL_DOWN_SEC")"
CSV_HEADER="nr_sleepy_workers,avg_mops,avg_min_us,avg_mean_us,avg_p50_us,avg_p95_us,avg_p99_us,avg_max_us"
FIXED_ARGS=(-c "$CL_WORKERS" -b "$BATCH_WORKERS" -w "$COMPUTE_OPS" -i "$ITERATIONS" -p "$PERIOD_MS")

# =================== 1. EEVDF BASELINE =================== #
run_synthetic_sweep "EEVDF" "$EEVDF_OUT" "$CONFIG_LINE" "$CSV_HEADER" \
    -s "$START_SLEEPY" "$END_SLEEPY" "$STEP_SLEEPY" "$TRIALS" "$COOL_DOWN_SEC" "mops_first" "${FIXED_ARGS[@]}"

# =================== 2. GRID SCHEDULER =================== #
echo "[*] Launching grid_sched (prod mode, default timeslices)..."
start_grid_sched "" "$OUTPUT_DIR/sched.stderr.log"
run_synthetic_sweep "grid" "$GRID_OUT" "$CONFIG_LINE" "$CSV_HEADER" \
    -s "$START_SLEEPY" "$END_SLEEPY" "$STEP_SLEEPY" "$TRIALS" "$COOL_DOWN_SEC" "mops_first" "${FIXED_ARGS[@]}"
stop_grid_sched

echo "[+] Done. Results written to $EEVDF_OUT and $GRID_OUT"
