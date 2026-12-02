#!/usr/bin/env bash
set -euo pipefail

# Evaluates scx_grid work stealing (Part 1: pinned on CPU 0 then unpinned)
# and initial load-balancing placement (Part 2: unpinned from start).

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

# =================== CONFIGURATION =================== #
# k: spinning processes spawned per available CPU core
k=2

PIN_HOLD_SEC=5
STEAL_RUN_SEC=120
LOAD_BALANCE_RUN_SEC=30

OUTPUT_DIR="$REPO_ROOT/benchmarks/data/balancing"
STEAL_LOG="$OUTPUT_DIR/stealing.log"
STEAL_OUT="$OUTPUT_DIR/stealing.out"
LB_LOG="$OUTPUT_DIR/load_balance.log"
LB_OUT="$OUTPUT_DIR/load_balance.out"
# ===================================================== #

SPINNER_BIN=""
SPAWNED_PIDS=()

kill_spinners() {
    if [[ ${#SPAWNED_PIDS[@]} -gt 0 ]]; then
        kill "${SPAWNED_PIDS[@]}" 2>/dev/null || true
        wait "${SPAWNED_PIDS[@]}" 2>/dev/null || true
        SPAWNED_PIDS=()
    fi
}

cleanup() {
    kill_spinners
    stop_grid_sched
    [[ -n "$SPINNER_BIN" ]] && rm -f "$SPINNER_BIN"
}
trap cleanup EXIT INT TERM

# Aggregates per-second CPU occupancy from an events.log file for tracked PIDs.
parse_cpu_distribution() {
    local log_path="$1"
    local nr_cpus="$2"
    local duration_sec="$3"
    local out_path="$4"
    shift 4
    local pid_list="$*"

    write_system_header "$out_path"

    python3 - "$log_path" "$nr_cpus" "$duration_sec" "$pid_list" >> "$out_path" << 'PYEOF'
import re
import sys

log_path = sys.argv[1]
nr_cpus = int(sys.argv[2])
duration_sec = int(sys.argv[3])
tracked_pids = set(sys.argv[4].split())

# Matches any per-PID event carrying a CPU coordinate (TASK_RUNNING, TASK_STOPPING, TASK_ENQUEUE, TASK_PREEMPT, TASK_CANCELLED)
pid_evt_re = re.compile(
    r"EVENT\s+\[(\d+)\]:\s+(TASK_RUNNING|TASK_STOPPING|TASK_ENQUEUE|TASK_PREEMPT|TASK_CANCELLED)\s+.*?\bpid=(\d+)\b.*?\(cpu=(\d+),"
)
start_re = re.compile(r"EVENT\s+\[(\d+)\]:\s+SCHED_START\b")

events = []
sched_start_ns = None

with open(log_path, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        ms = start_re.search(line)
        if ms and sched_start_ns is None:
            sched_start_ns = int(ms.group(1))
            continue
        m = pid_evt_re.search(line)
        if not m:
            continue
        ts, pid, cpu = int(m.group(1)), m.group(3), int(m.group(4))
        if pid in tracked_pids and 0 <= cpu < nr_cpus:
            events.append((ts, pid, cpu))

header = ["time"] + [f"cpu{c}" for c in range(nr_cpus)]
print(",".join(header))

if not events:
    for sec in range(1, duration_sec + 1):
        print(",".join([str(sec)] + ["0"] * nr_cpus))
    sys.exit(0)

events.sort(key=lambda x: x[0])
t0_ns = events[0][0]
pid_cpu = {}
evt_idx = 0
n_events = len(events)

for sec in range(1, duration_sec + 1):
    cutoff_ns = t0_ns + sec * 1_000_000_000
    while evt_idx < n_events and events[evt_idx][0] <= cutoff_ns:
        _, pid, cpu = events[evt_idx]
        pid_cpu[pid] = cpu
        evt_idx += 1

    counts = [0] * nr_cpus
    for cpu in pid_cpu.values():
        counts[cpu] += 1

    print(",".join([str(sec)] + [str(c) for c in counts]))
PYEOF
}

sudo -v

NR_CPUS="$(nproc)"
TOTAL_PROCS=$((k * NR_CPUS))
ALL_CPUS="0-$((NR_CPUS - 1))"

mkdir -p "$OUTPUT_DIR"
rm -f "$STEAL_LOG" "$STEAL_OUT" "$LB_LOG" "$LB_OUT"

ensure_sched_build "debug"

# Build lightweight pure-spin helper binary (empty spin loop, zero voluntary syscalls)
SPINNER_BIN="$(mktemp /tmp/grid_spin_XXXXXX)"
cc -O0 -x c - -o "$SPINNER_BIN" << 'CEOF'
#include <signal.h>
static volatile sig_atomic_t running = 1;
static void on_term(int sig) { (void)sig; running = 0; }
int main(void) {
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    while (running) {
        /* empty spin loop */
    }
    return 0;
}
CEOF

# =================== PART 1: WORK STEALING =================== #
echo "[*] Part 1 (Work Stealing): launching grid_sched (DEBUG) -> $STEAL_LOG"
start_grid_sched "$STEAL_LOG" "$OUTPUT_DIR/stealing_sched.stderr.log"

echo "[*] Spawning $TOTAL_PROCS processes (k=$k * N=$NR_CPUS) pinned to CPU 0..."
SPAWNED_PIDS=()
for ((i = 0; i < TOTAL_PROCS; i++)); do
    taskset -c 0 "$SPINNER_BIN" &
    SPAWNED_PIDS+=($!)
done

echo "[*] Holding CPU 0 pin for ${PIN_HOLD_SEC}s..."
sleep "$PIN_HOLD_SEC"

echo "[*] Unpinning all $TOTAL_PROCS processes across CPUs $ALL_CPUS..."
for pid in "${SPAWNED_PIDS[@]}"; do
    taskset -apc "$ALL_CPUS" "$pid" >/dev/null 2>&1 || true
done

echo "[*] Waiting ${STEAL_RUN_SEC}s for work stealing observation..."
sleep "$STEAL_RUN_SEC"

STEAL_PIDS="${SPAWNED_PIDS[*]}"
kill_spinners
sleep 0.5
stop_grid_sched

echo "[*] Parsing $STEAL_LOG -> $STEAL_OUT"
parse_cpu_distribution "$STEAL_LOG" "$NR_CPUS" "$((PIN_HOLD_SEC + STEAL_RUN_SEC))" "$STEAL_OUT" "$STEAL_PIDS"

# =================== PART 2: INITIAL LOAD BALANCING =================== #
echo "[*] Part 2 (Load Balancing): relaunching grid_sched (DEBUG) -> $LB_LOG"
start_grid_sched "$LB_LOG" "$OUTPUT_DIR/load_balance_sched.stderr.log"

echo "[*] Spawning $TOTAL_PROCS unpinned spinning processes (k=$k * N=$NR_CPUS)..."
SPAWNED_PIDS=()
for ((i = 0; i < TOTAL_PROCS; i++)); do
    "$SPINNER_BIN" &
    SPAWNED_PIDS+=($!)
done

echo "[*] Waiting ${LOAD_BALANCE_RUN_SEC}s for load balancing observation..."
sleep "$LOAD_BALANCE_RUN_SEC"

LB_PIDS="${SPAWNED_PIDS[*]}"
kill_spinners
sleep 0.5
stop_grid_sched

echo "[*] Parsing $LB_LOG -> $LB_OUT"
parse_cpu_distribution "$LB_LOG" "$NR_CPUS" "$LOAD_BALANCE_RUN_SEC" "$LB_OUT" "$LB_PIDS"

echo "[+] Done. Outputs written to $STEAL_OUT and $LB_OUT"
