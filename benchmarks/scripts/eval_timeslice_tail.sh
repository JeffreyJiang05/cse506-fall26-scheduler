#!/usr/bin/env bash
set -euo pipefail

# Evaluates scx_grid under the high_lat_short workload across two column
# timeslice configurations (default 0.5-64ms vs shortened 0.5-8ms) to isolate
# the impact of timeslice length on tail wakeup latency.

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
END_SLEEPY=$((NR_CPUS * 3))         # -s ending value
STEP_SLEEPY="$NR_CPUS"              # step increase for -s
TRIALS=3                            # repetitions per -s value to average
COOL_DOWN_SEC=10                    # minimum cool-down between successive runs

DEFAULT_SLICES="500:1000:2000:4000:8000:16000:32000:64000"
SHORT_SLICES="500:1000:1500:2000:3000:4000:6000:8000"

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/timeslice_tail"
DEFAULT_OUT="$OUTPUT_DIR/default.out"
SHORT_OUT="$OUTPUT_DIR/short.out"
# ===================================================== #

SHORT_SLICES_CFG=""

cleanup() {
    stop_grid_sched
    if [[ -n "$SHORT_SLICES_CFG" ]]; then
        rm -f "$SHORT_SLICES_CFG"
    fi
}
trap cleanup EXIT INT TERM

mkdir -p "$OUTPUT_DIR"
rm -f "$DEFAULT_OUT" "$SHORT_OUT"

ensure_sched_build "prod"
make -C "$REPO_ROOT/benchmarks/synthetic" >/dev/null

SHORT_SLICES_CFG="$(mktemp /tmp/grid_short_slices_XXXXXX.cfg)"
printf '%s' "$SHORT_SLICES" > "$SHORT_SLICES_CFG"

CSV_HEADER="nr_sleepy_workers,avg_mops,avg_min_us,avg_mean_us,avg_p50_us,avg_p95_us,avg_p99_us,avg_max_us"
FIXED_ARGS=(-c "$CL_WORKERS" -b "$BATCH_WORKERS" -w "$COMPUTE_OPS" -i "$ITERATIONS" -p "$PERIOD_MS")

make_config_line() {
    local slices_cfg="$1"
    printf '# CL_WORKERS=%s, BATCH_WORKERS=%s, COMPUTE_OPS=%s, ITERATIONS=%s, PERIOD_MS=%s, START_SLEEPY=%s, END_SLEEPY=%s, STEP_SLEEPY=%s, TRIALS=%s, COOL_DOWN_SEC=%s, GRID_SLICES=%s' \
        "$CL_WORKERS" "$BATCH_WORKERS" "$COMPUTE_OPS" "$ITERATIONS" "$PERIOD_MS" \
        "$START_SLEEPY" "$END_SLEEPY" "$STEP_SLEEPY" "$TRIALS" "$COOL_DOWN_SEC" "$slices_cfg"
}

# =================== 1. DEFAULT TIMESLICES =================== #
echo "[*] Launching grid_sched (prod mode, default slices=$DEFAULT_SLICES)..."
start_grid_sched "" "$OUTPUT_DIR/default_sched.stderr.log"
run_synthetic_sweep "grid-default" "$DEFAULT_OUT" "$(make_config_line "$DEFAULT_SLICES")" "$CSV_HEADER" \
    -s "$START_SLEEPY" "$END_SLEEPY" "$STEP_SLEEPY" "$TRIALS" "$COOL_DOWN_SEC" "mops_first" "${FIXED_ARGS[@]}"
stop_grid_sched

echo "[*] Cooling down for ${COOL_DOWN_SEC}s before switching timeslice configuration..."
sleep "$COOL_DOWN_SEC"

# =================== 2. SHORTENED TIMESLICES =================== #
echo "[*] Launching grid_sched (prod mode, short slices=$SHORT_SLICES)..."
start_grid_sched "" "$OUTPUT_DIR/short_sched.stderr.log" -q "$SHORT_SLICES_CFG"
run_synthetic_sweep "grid-short" "$SHORT_OUT" "$(make_config_line "$SHORT_SLICES")" "$CSV_HEADER" \
    -s "$START_SLEEPY" "$END_SLEEPY" "$STEP_SLEEPY" "$TRIALS" "$COOL_DOWN_SEC" "mops_first" "${FIXED_ARGS[@]}"
stop_grid_sched

echo "[+] Done. Results written to $DEFAULT_OUT and $SHORT_OUT"
