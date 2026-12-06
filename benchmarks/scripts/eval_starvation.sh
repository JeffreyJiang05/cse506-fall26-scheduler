#!/usr/bin/env bash
set -euo pipefail

# Evaluates starvation freedom by running CPU-bound fibo alongside I/O-intensive
# sysbench fileio (started after a configurable delay) under EEVDF and scx_grid,
# sampling cumulative CPU runtime (real execution time) every 0.1 seconds.

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

# =================== CUSTOMIZABLE PARAMETERS =================== #
# CPU affinity pinning (avoid CPU 0 boot/IRQ housekeeping; "" = unpinned)
PIN_CPU="3"

# fibo options (-s: silent CPU-intensive, -b: Binet's formula, <N>: sequence length)
# Sized for ~30s runtime so fibo runs before, during, and after sysbench contention
FIBO_FLAGS=(-s -b 20000000)

# Delay (seconds) after fibo starts before launching sysbench fileio
SYSBENCH_DELAY_SEC=7

# sysbench fileio options (buffered page-cache I/O with 4 threads to generate real CPU contention)
SYSBENCH_WORKDIR="/tmp/scx_grid_starvation_io"
SYSBENCH_PREPARE_FLAGS=(--file-num=4 --file-total-size=256M)
SYSBENCH_RUN_FLAGS=(--threads=4 --file-num=4 --file-total-size=256M --file-test-mode=rndrw --time=10)

# Sampling period (seconds) and cool-down between scheduler runs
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

run_starvation_trial() {
    local sched_name="$1"
    local fibo_tmp="$2"
    local sys_tmp="$3"

    local nr_cpus sampler_prefix=()
    nr_cpus="$(nproc)"
    if (( nr_cpus > 1 )); then
        local sampler_cpu="0"
        if [[ "$PIN_CPU" == "0" ]]; then
            sampler_cpu="1"
        fi
        sampler_prefix=(taskset -c "$sampler_cpu")
    fi

    ${sampler_prefix[@]+"${sampler_prefix[@]}"} python3 - \
        "$sched_name" \
        "$PIN_CPU" \
        "$SYSBENCH_DELAY_SEC" \
        "$SAMPLE_INTERVAL" \
        "$REPO_ROOT/benchmarks/fibo/fibo" \
        "$REPO_ROOT/benchmarks/sysbench/src/sysbench" \
        "$SYSBENCH_WORKDIR" \
        "$fibo_tmp" \
        "$sys_tmp" \
        --fibo "${FIBO_FLAGS[@]}" \
        --sysbench "${SYSBENCH_RUN_FLAGS[@]}" << 'PYEOF'
import os
import signal
import subprocess
import sys
import time

(
    sched_name,
    pin_cpu,
    delay_str,
    interval_str,
    fibo_bin,
    sysbench_bin,
    sysbench_workdir,
    fibo_out_path,
    sys_out_path,
) = sys.argv[1:10]

rest = sys.argv[10:]
fibo_idx = rest.index("--fibo")
sys_idx = rest.index("--sysbench")
fibo_flags = rest[fibo_idx + 1 : sys_idx]
sys_flags = rest[sys_idx + 1 :]

delay_ns = int(round(float(delay_str) * 1_000_000_000))
interval_ns = int(round(float(interval_str) * 1_000_000_000))

taskset_prefix = ["taskset", "-c", pin_cpu] if pin_cpu else []
fibo_cmd = taskset_prefix + [fibo_bin] + fibo_flags
sys_cmd = taskset_prefix + [sysbench_bin, "fileio"] + sys_flags + ["run"]


def sample_pid_schedstat(root_pid):
    """Sum /proc/<pid>/task/*/schedstat across root_pid and its descendants."""
    pids = [root_pid]
    seen = {root_pid}
    idx = 0
    while idx < len(pids):
        p = pids[idx]
        idx += 1
        task_dir = f"/proc/{p}/task"
        try:
            tids = os.listdir(task_dir)
        except OSError:
            continue
        for tid in tids:
            try:
                with open(f"{task_dir}/{tid}/children", "r", encoding="utf-8") as cf:
                    for tok in cf.read().split():
                        cpid = int(tok)
                        if cpid not in seen:
                            seen.add(cpid)
                            pids.append(cpid)
            except (OSError, ValueError):
                continue

    exec_ns = 0
    wait_ns = 0
    slices = 0
    found = False
    for p in pids:
        task_dir = f"/proc/{p}/task"
        try:
            tids = os.listdir(task_dir)
        except OSError:
            continue
        for tid in tids:
            try:
                with open(f"{task_dir}/{tid}/schedstat", "r", encoding="utf-8") as sf:
                    parts = sf.read().split()
                    if len(parts) >= 3:
                        exec_ns += int(parts[0])
                        wait_ns += int(parts[1])
                        slices += int(parts[2])
                        found = True
            except (OSError, ValueError):
                continue

    if not found:
        return None
    return exec_ns / 1e6, wait_ns / 1e6, slices


fibo_proc = None
sys_proc = None


def terminate_children():
    for proc in (fibo_proc, sys_proc):
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
    for proc in (fibo_proc, sys_proc):
        if proc is not None and proc.poll() is None:
            try:
                proc.wait(timeout=2)
            except (OSError, subprocess.TimeoutExpired):
                try:
                    proc.kill()
                except OSError:
                    pass


def on_signal(signum, _frame):
    terminate_children()
    sys.exit(128 + signum)


signal.signal(signal.SIGINT, on_signal)
signal.signal(signal.SIGTERM, on_signal)

try:
    with open(fibo_out_path, "a", encoding="utf-8") as f_log, \
         open(sys_out_path, "a", encoding="utf-8") as s_log:

        print(f"[*] [{sched_name}] Launching fibo ({' '.join(fibo_flags)})...", flush=True)
        fibo_proc = subprocess.Popen(
            fibo_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
        )
        start_ns = time.monotonic_ns()
        next_tick_ns = start_ns
        sys_started = False

        while True:
            now_ns = time.monotonic_ns()
            if not sys_started and (now_ns - start_ns) >= delay_ns:
                elapsed_launch = (now_ns - start_ns) / 1e9
                print(
                    f"[*] [{sched_name}] Launching sysbench fileio at t={elapsed_launch:.3f}s...",
                    flush=True,
                )
                sys_proc = subprocess.Popen(
                    sys_cmd,
                    cwd=sysbench_workdir,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                sys_started = True

            f_alive = fibo_proc.poll() is None
            if f_alive:
                stats = sample_pid_schedstat(fibo_proc.pid)
                sample_ns = time.monotonic_ns()
                if stats is not None:
                    f_exec, f_wait, f_slices = stats
                    f_log.write(
                        f"{sched_name},{(sample_ns - start_ns) / 1e9:.3f},"
                        f"{f_exec:.3f},{f_wait:.3f},{f_slices}\n"
                    )

            s_alive = sys_proc is not None and sys_proc.poll() is None
            if s_alive:
                stats = sample_pid_schedstat(sys_proc.pid)
                sample_ns = time.monotonic_ns()
                if stats is not None:
                    s_exec, s_wait, s_slices = stats
                    s_log.write(
                        f"{sched_name},{(sample_ns - start_ns) / 1e9:.3f},"
                        f"{s_exec:.3f},{s_wait:.3f},{s_slices}\n"
                    )

            if not f_alive and sys_started and not s_alive:
                break

            next_tick_ns += interval_ns
            sleep_s = (next_tick_ns - time.monotonic_ns()) / 1e9
            if sleep_s > 0:
                time.sleep(sleep_s)

    if fibo_proc is not None:
        fibo_proc.wait()
    if sys_proc is not None:
        sys_proc.wait()
finally:
    terminate_children()
PYEOF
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
