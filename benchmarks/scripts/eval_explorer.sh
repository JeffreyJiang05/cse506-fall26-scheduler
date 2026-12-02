#!/usr/bin/env bash
set -euo pipefail

# Evaluates whether scx_grid dynamically adjusts process grid placement
# using benchmarks/explorer/explorer and debug ring-buffer telemetry.

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

# =================== CONFIGURATION =================== #
OUTPUT_DIR="$REPO_ROOT/benchmarks/data/explorer"
EVENTS_LOG="$OUTPUT_DIR/events.log"
OUT_FILE="$OUTPUT_DIR/explorer.out"
EXPLORER_FLAGS=()
# ===================================================== #

cleanup() {
    stop_grid_sched
}
trap cleanup EXIT INT TERM

sudo -v

mkdir -p "$OUTPUT_DIR"
rm -f "$EVENTS_LOG" "$OUT_FILE"

ensure_sched_build "debug"
make -C "$REPO_ROOT/benchmarks/explorer" >/dev/null

echo "[*] Launching grid_sched (DEBUG mode) -> $EVENTS_LOG"
start_grid_sched "$EVENTS_LOG" "$OUTPUT_DIR/sched.stderr.log"

echo "[*] Running explorer benchmark..."
"$REPO_ROOT/benchmarks/explorer/explorer" "${EXPLORER_FLAGS[@]}" &
EXPLORER_PID=$!
wait "$EXPLORER_PID"

# Give user-space ring buffer polling a moment to flush remaining events
sleep 0.5
stop_grid_sched

echo "[*] Parsing cell transitions for PID $EXPLORER_PID -> $OUT_FILE"
write_system_header "$OUT_FILE"

python3 - "$EVENTS_LOG" "$EXPLORER_PID" >> "$OUT_FILE" << 'PYEOF'
import re
import sys

log_path, target_pid = sys.argv[1], sys.argv[2]
pattern = re.compile(
    r"EVENT\s+\[(\d+)\]:\s+TASK_ENQUEUE\s+.*\bpid=" + re.escape(target_pid) +
    r"\b.*new_dsq=0x[0-9a-fA-F]+\s+\(cpu=(\d+),\s*row=(\d+),\s*col=(\d+)\)"
)

transitions = []
last_cell = None

with open(log_path, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        m = pattern.search(line)
        if not m:
            continue
        cell = (int(m.group(2)), int(m.group(3)), int(m.group(4)))
        if cell != last_cell:
            transitions.append(cell)
            last_cell = cell

print(f"# tracked_pid={target_pid}, unique_consecutive_placements={len(transitions)}")
print("step,cpu,row,col")
for idx, (cpu, row, col) in enumerate(transitions, start=1):
    print(f"{idx},{cpu},{row},{col}")
PYEOF

echo "[+] Done. Results written to $OUT_FILE"
