#!/usr/bin/env bash
set -euo pipefail

# Evaluates starvation freedom by running CPU-bound fibo alongside I/O-intensive
# sysbench fileio (started after a configurable delay) under EEVDF and scx_grid,
# sampling cumulative CPU runtime (real execution time) every 0.1 seconds.

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

# =================== CUSTOMIZABLE PARAMETERS =================== #
# CPU affinity pinning (e.g. "0" forces direct contention on CPU 0; "" = unpinned)
PIN_CPU="0"

# fibo options (-s: silent CPU-intensive, -b: Binet's formula, <N>: sequence length)
FIBO_FLAGS=(-s -b 10000000)

# Delay (seconds) after fibo starts before launching sysbench fileio
SYSBENCH_DELAY_SEC=7

# sysbench fileio options
SYSBENCH_WORKDIR="/tmp/scx_grid_starvation_io"
SYSBENCH_PREPARE_FLAGS=(--file-num=4 --file-total-size=256M)
SYSBENCH_RUN_FLAGS=(--threads=1 --file-num=4 --file-total-size=256M --file-test-mode=rndrw --file-extra-flags=direct --time=10)

# Sampling period (every 0.1 seconds) and cool-down between scheduler runs
SAMPLE_INTERVAL=0.1
COOL_DOWN_SEC=10

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/starvation"
FIBO_OUT="$OUTPUT_DIR/fibo.out"
SYSBENCH_OUT="$OUTPUT_DIR/sysbench.out"
# =============================================================== #

FIBO_PID=""
SYSBENCH_PID=""

cleanup() {
    [[ -n "$FIBO_PID" ]] && kill "$FIBO_PID" 2>/dev/null || true
    [[ -n "$SYSBENCH_PID" ]] && kill "$SYSBENCH_PID" 2>/dev/null || true
    stop_grid_sched
    if [[ -d "$SYSBENCH_WORKDIR" ]]; then
        (cd "$SYSBENCH_WORKDIR" && "$REPO_ROOT/benchmarks/sysbench/src/sysbench" fileio "${SYSBENCH_PREPARE_FLAGS[@]}" cleanup >/dev/null 2>&1) || true
        rm -rf "$SYSBENCH_WORKDIR"
    fi
}
trap cleanup EXIT INT TERM

# Sums /proc/<pid>/task/*/schedstat (and any descendant processes) -> "<exec_ms> <wait_ms> <slices>"
sample_pid_schedstat() {
    local root_pid="$1"
    if [[ -z "$root_pid" || ! -d "/proc/$root_pid/task" ]]; then
        printf '0.000 0.000 0\n'
        return
    fi

    local -a pids=("$root_pid")
    local idx=0 p tid_children children_line child
    while (( idx < ${#pids[@]} )); do
        p="${pids[$idx]}"
        idx=$((idx + 1))
        for tid_children in /proc/"$p"/task/*/children; do
            children_line=""
            IFS= read -r children_line <"$tid_children" 2>/dev/null || true
            [[ -n "$children_line" ]] || continue
            for child in $children_line; do
                if [[ -d "/proc/$child/task" ]]; then
                    pids+=("$child")
                fi
            done
        done
    done

    local -a stat_files=()
    local sf
    for p in "${pids[@]}"; do
        for sf in /proc/"$p"/task/*/schedstat; do
            if [[ -r "$sf" ]]; then
                stat_files+=("$sf")
            fi
        done
    done

    if (( ${#stat_files[@]} == 0 )); then
        printf '0.000 0.000 0\n'
        return
    fi

    awk '{ exec += $1; wait_ns += $2; slices += $3 }
         END { printf "%.3f %.3f %d\n", exec / 1e6, wait_ns / 1e6, slices }' \
         "${stat_files[@]}" 2>/dev/null || printf '0.000 0.000 0\n'
}

run_starvation_trial() {
    local sched_name="$1"
    local fibo_tmp="$2"
    local sys_tmp="$3"

    local taskset_prefix=()
    if [[ -n "$PIN_CPU" ]]; then
        taskset_prefix=(taskset -c "$PIN_CPU")
    fi

    echo "[*] [$sched_name] Launching fibo (${FIBO_FLAGS[*]})..."
    "${taskset_prefix[@]}" "$REPO_ROOT/benchmarks/fibo/fibo" "${FIBO_FLAGS[@]}" >/dev/null 2>&1 &
    FIBO_PID=$!

    local start_ns now_ns elapsed_s sys_started=0
    start_ns="$(date +%s%N)"

    while true; do
        now_ns="$(date +%s%N)"
        elapsed_s="$(awk "BEGIN { printf \"%.1f\", ($now_ns - $start_ns) / 1e9 }")"

        if [[ $sys_started -eq 0 ]] && awk "BEGIN { exit !($elapsed_s >= $SYSBENCH_DELAY_SEC) }"; then
            echo "[*] [$sched_name] Launching sysbench fileio at t=${elapsed_s}s..."
            (cd "$SYSBENCH_WORKDIR" && exec "${taskset_prefix[@]}" "$REPO_ROOT/benchmarks/sysbench/src/sysbench" fileio "${SYSBENCH_RUN_FLAGS[@]}" run >/dev/null 2>&1) &
            SYSBENCH_PID=$!
            sys_started=1
        fi

        local fibo_alive=0 sys_alive=0
        if [[ -n "$FIBO_PID" ]] && kill -0 "$FIBO_PID" 2>/dev/null; then
            fibo_alive=1
            read -r f_exec f_wait f_slices <<< "$(sample_pid_schedstat "$FIBO_PID")"
            printf '%s,%s,%s,%s,%s\n' "$sched_name" "$elapsed_s" "$f_exec" "$f_wait" "$f_slices" >> "$fibo_tmp"
        fi

        if [[ -n "$SYSBENCH_PID" ]] && kill -0 "$SYSBENCH_PID" 2>/dev/null; then
            sys_alive=1
            read -r s_exec s_wait s_slices <<< "$(sample_pid_schedstat "$SYSBENCH_PID")"
            printf '%s,%s,%s,%s,%s\n' "$sched_name" "$elapsed_s" "$s_exec" "$s_wait" "$s_slices" >> "$sys_tmp"
        fi

        if [[ $fibo_alive -eq 0 && ($sys_started -eq 1 && $sys_alive -eq 0) ]]; then
            break
        fi

        sleep "$SAMPLE_INTERVAL"
    done

    wait "$FIBO_PID" 2>/dev/null || true
    [[ -n "$SYSBENCH_PID" ]] && wait "$SYSBENCH_PID" 2>/dev/null || true
    FIBO_PID=""
    SYSBENCH_PID=""
}

sudo -v

mkdir -p "$OUTPUT_DIR" "$SYSBENCH_WORKDIR"
rm -f "$FIBO_OUT" "$SYSBENCH_OUT"

ensure_sched_build "prod"
make -C "$REPO_ROOT/benchmarks/fibo" >/dev/null

echo "[*] Preparing sysbench fileio working set in $SYSBENCH_WORKDIR..."
(cd "$SYSBENCH_WORKDIR" && "$REPO_ROOT/benchmarks/sysbench/src/sysbench" fileio "${SYSBENCH_PREPARE_FLAGS[@]}" prepare >/dev/null)

FIBO_TMP="$(mktemp)"
SYS_TMP="$(mktemp)"
trap 'rm -f "$FIBO_TMP" "$SYS_TMP"; cleanup' EXIT INT TERM

# 1. Baseline under EEVDF
run_starvation_trial "eevdf" "$FIBO_TMP" "$SYS_TMP"

echo "[*] Cooling down for ${COOL_DOWN_SEC}s before launching scx_grid..."
sleep "$COOL_DOWN_SEC"

# 2. Evaluation under scx_grid
echo "[*] Launching grid_sched (prod mode)..."
start_grid_sched "" "$OUTPUT_DIR/sched.stderr.log"
run_starvation_trial "grid" "$FIBO_TMP" "$SYS_TMP"
stop_grid_sched

# Write final .out files with required headers + configuration + CSV data
for target_pair in "$FIBO_OUT:$FIBO_TMP" "$SYSBENCH_OUT:$SYS_TMP"; do
    out="${target_pair%%:*}"
    tmp="${target_pair#*:}"
    write_system_header "$out"
    {
        printf '# PIN_CPU=%s, FIBO_FLAGS="%s", SYSBENCH_DELAY_SEC=%s, SYSBENCH_RUN_FLAGS="%s", SAMPLE_INTERVAL=%s\n' \
               "$PIN_CPU" "${FIBO_FLAGS[*]}" "$SYSBENCH_DELAY_SEC" "${SYSBENCH_RUN_FLAGS[*]}" "$SAMPLE_INTERVAL"
        printf '\n'
        printf 'scheduler,time_sec,exec_ms,wait_ms,slices\n'
        cat "$tmp"
    } >> "$out"
done

echo "[+] Done. Results written to $FIBO_OUT and $SYSBENCH_OUT"
