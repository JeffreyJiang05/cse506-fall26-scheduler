#!/usr/bin/env bash
set -euo pipefail

# Evaluates scx_grid vs Linux EEVDF across increasing cpustress worker counts.

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

sudo -v

# =================== CONFIGURATION =================== #
START_THREADS_PER_CORE=1  # -t starting value
END_THREADS_PER_CORE=4    # -t ending value
STEP_THREADS_PER_CORE=1   # step increase for threads per core
CPUSTRESS_ITERS=10000     # -i: outer compute iterations per thread
WORKING_SET_KB=64         # -s: working set size per thread (KiB)
REPEAT_ITERS=3            # trials per threads-per-core value to average
COOL_DOWN_SEC=10          # minimum cool-down between successive runs

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/cpustress"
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
make -C "$REPO_ROOT/benchmarks/cpustress" >/dev/null

init_cpustress_out() {
    local outfile="$1"
    write_system_header "$outfile"
    {
        printf '# START_THREADS_PER_CORE=%s, END_THREADS_PER_CORE=%s, STEP_THREADS_PER_CORE=%s, CPUSTRESS_ITERS=%s, WORKING_SET_KB=%s, REPEAT_ITERS=%s, COOL_DOWN_SEC=%s\n' \
               "$START_THREADS_PER_CORE" "$END_THREADS_PER_CORE" "$STEP_THREADS_PER_CORE" \
               "$CPUSTRESS_ITERS" "$WORKING_SET_KB" "$REPEAT_ITERS" "$COOL_DOWN_SEC"
        printf '\n'
        printf 'nr_workers_per_cpu,avg_rt,avg_throughput\n'
    } >> "$outfile"
}

run_cpustress_sweep() {
    local label="$1"
    local outfile="$2"

    init_cpustress_out "$outfile"

    for ((t = START_THREADS_PER_CORE; t <= END_THREADS_PER_CORE; t += STEP_THREADS_PER_CORE)); do
        local sum_rt="0"
        local sum_mops="0"

        for ((iter = 1; iter <= REPEAT_ITERS; iter++)); do
            echo "[*] [$label] Running cpustress -t $t -i $CPUSTRESS_ITERS -s $WORKING_SET_KB (iter $iter/$REPEAT_ITERS)..."
            local line elapsed mops
            line="$("$REPO_ROOT/benchmarks/cpustress/cpustress" -t "$t" -i "$CPUSTRESS_ITERS" -s "$WORKING_SET_KB" -q)"
            elapsed="$(printf '%s\n' "$line" | sed -n 's/.*elapsed=\([0-9.]*\).*/\1/p')"
            mops="$(printf '%s\n' "$line" | sed -n 's/.*mops=\([0-9.]*\).*/\1/p')"

            sum_rt="$(awk "BEGIN { printf \"%.6f\", $sum_rt + $elapsed }")"
            sum_mops="$(awk "BEGIN { printf \"%.4f\", $sum_mops + $mops }")"

            echo "[*] [$label] Cooling down for ${COOL_DOWN_SEC}s..."
            sleep "$COOL_DOWN_SEC"
        done

        local avg_rt avg_mops
        avg_rt="$(awk "BEGIN { printf \"%.6f\", $sum_rt / $REPEAT_ITERS }")"
        avg_mops="$(awk "BEGIN { printf \"%.4f\", $sum_mops / $REPEAT_ITERS }")"
        printf '%d,%s,%s\n' "$t" "$avg_rt" "$avg_mops" >> "$outfile"
    done
}

# =================== 1. EEVDF BASELINE =================== #
run_cpustress_sweep "EEVDF" "$EEVDF_OUT"

# =================== 2. GRID SCHEDULER =================== #
echo "[*] Launching grid_sched (prod mode)..."
start_grid_sched "" "$OUTPUT_DIR/sched.stderr.log"
run_cpustress_sweep "grid" "$GRID_OUT"
stop_grid_sched

echo "[+] Done. Results written to $EEVDF_OUT and $GRID_OUT"
