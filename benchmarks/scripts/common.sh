#!/usr/bin/env bash
# Shared helpers for scx_grid evaluation benchmark scripts.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

GRID_SUDO_PID=""

# Writes the mandatory 5-line system metadata header + blank line to $1.
write_system_header() {
    local outfile="$1"
    local ts kernel cpu_name nr_cpus caches

    ts="$(date -Iseconds)"
    kernel="$(uname -r)"
    cpu_name="$(awk -F: '/model name/{gsub(/^[ \t]+/, "", $2); print $2; exit}' /proc/cpuinfo)"
    if [[ -z "$cpu_name" ]]; then
        cpu_name="$(lscpu | awk -F: '/Model name/{gsub(/^[ \t]+/, "", $2); print $2; exit}')"
    fi
    nr_cpus="$(nproc)"
    caches="$(lscpu | awk -F: '/cache:/{gsub(/^[ \t]+/, "", $2); s=(s ? s "; " : "") $1 ": " $2} END{print s}')"

    {
        printf '%s\n' "$ts"
        printf '%s\n' "$kernel"
        printf '%s\n' "$cpu_name"
        printf '%s\n' "$nr_cpus"
        printf '%s\n' "$caches"
        printf '\n'
    } > "$outfile"
}

# Ensures bin/grid_sched (and grid.bpf.o) is compiled in the requested mode ('prod' or 'debug').
ensure_sched_build() {
    local mode="$1"
    local stamp_file="$REPO_ROOT/build/version"
    local bpf_obj="$REPO_ROOT/build/bpf/grid.bpf.o"
    local cur_mode=""
    local bpf_matches=0

    if [[ -f "$stamp_file" ]]; then
        cur_mode="$(cat "$stamp_file" 2>/dev/null || true)"
    fi

    if [[ -f "$bpf_obj" ]]; then
        local has_events=0
        if llvm-readelf -r "$bpf_obj" 2>/dev/null | grep -qE "R_BPF_64_64[[:space:]].*grid_events"; then
            has_events=1
        fi
        if [[ "$mode" == "debug" && $has_events -eq 1 ]] || [[ "$mode" == "prod" && $has_events -eq 0 ]]; then
            bpf_matches=1
        fi
    fi

    if [[ "$cur_mode" != "$mode" || $bpf_matches -eq 0 || ! -x "$REPO_ROOT/bin/grid_sched" || \
          "$REPO_ROOT/src/bpf/grid.bpf.c" -nt "$REPO_ROOT/bin/grid_sched" || \
          "$REPO_ROOT/src/sched.c" -nt "$REPO_ROOT/bin/grid_sched" ]]; then
        echo "[*] Building grid_sched in '$mode' mode..."
        make -C "$REPO_ROOT" clean >/dev/null
        make -C "$REPO_ROOT" "$mode" >/dev/null
    fi
}

# Starts grid_sched in the background (optional $1: -o event_log_path, optional $2: stderr_log, $3+: extra grid_sched flags).
start_grid_sched() {
    local event_log="${1:-}"
    local err_log="${2:-/dev/null}"
    local args=()

    if [[ -n "$event_log" ]]; then
        args+=(-o "$event_log")
    fi
    if [[ $# -gt 2 ]]; then
        shift 2
        args+=("$@")
    fi

    sudo "$REPO_ROOT/bin/grid_sched" "${args[@]}" >/dev/null 2>"$err_log" &
    GRID_SUDO_PID=$!

    local tries=0
    while [[ $tries -lt 100 ]]; do
        if [[ -r /sys/kernel/sched_ext/state ]] && [[ "$(cat /sys/kernel/sched_ext/state 2>/dev/null)" == "enabled" ]]; then
            return 0
        fi
        if ! kill -0 "$GRID_SUDO_PID" 2>/dev/null; then
            echo "Error: grid_sched exited prematurely while loading." >&2
            return 1
        fi
        sleep 0.1
        tries=$((tries + 1))
    done

    echo "Error: Timed out waiting for sched_ext to become enabled." >&2
    return 1
}

# Gracefully stops grid_sched and waits for sched_ext to detach.
stop_grid_sched() {
    if [[ -n "${GRID_SUDO_PID:-}" ]]; then
        sudo pkill -TERM -x grid_sched 2>/dev/null || true
        sudo kill -TERM "$GRID_SUDO_PID" 2>/dev/null || true
        wait "$GRID_SUDO_PID" 2>/dev/null || true
        GRID_SUDO_PID=""
    fi

    local tries=0
    while [[ $tries -lt 50 ]]; do
        if [[ ! -r /sys/kernel/sched_ext/state ]] || [[ "$(cat /sys/kernel/sched_ext/state 2>/dev/null)" == "disabled" ]]; then
            break
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
}

# Sweeps a single flag on benchmarks/synthetic/synthetic, averages quiet metrics across
# trials, and writes the system header + config line + CSV rows to $outfile.
run_synthetic_sweep() {
    local label="$1"
    local outfile="$2"
    local config_line="$3"
    local csv_header="$4"
    local sweep_flag="$5"
    local start_val="$6"
    local end_val="$7"
    local step_val="$8"
    local trials="$9"
    local cool_down="${10}"
    local col_order="${11}"
    shift 11
    local extra_args=("$@")

    write_system_header "$outfile"
    {
        printf '%s\n\n%s\n' "$config_line" "$csv_header"
    } >> "$outfile"

    local val
    for ((val = start_val; val <= end_val; val += step_val)); do
        local trial_lines=""
        local trial
        for ((trial = 1; trial <= trials; trial++)); do
            echo "[*] [$label] Running synthetic ${sweep_flag} ${val} ${extra_args[*]} (trial ${trial}/${trials})..."
            local line
            line="$("$REPO_ROOT/benchmarks/synthetic/synthetic" "$sweep_flag" "$val" "${extra_args[@]}" -q)"
            trial_lines+="${line}"$'\n'

            echo "[*] [$label] Cooling down for ${cool_down}s..."
            sleep "$cool_down"
        done

        python3 - "$val" "$col_order" "$trial_lines" >> "$outfile" << 'PYEOF'
import re
import sys

val = sys.argv[1]
col_order = sys.argv[2]
lines = [l for l in sys.argv[3].splitlines() if l.strip()]

keys = ("min", "mean", "p50", "p95", "p99", "max", "mops")
totals = {k: 0.0 for k in keys}
for line in lines:
    kv = dict(re.findall(r"(\w+)=([0-9.]+)", line))
    for k in keys:
        totals[k] += float(kv[k])

n = len(lines)
avgs = {k: f"{totals[k] / n:.2f}" for k in keys}
if col_order == "mops_first":
    cols = [val, avgs["mops"], avgs["min"], avgs["mean"], avgs["p50"], avgs["p95"], avgs["p99"], avgs["max"]]
else:
    cols = [val, avgs["min"], avgs["mean"], avgs["p50"], avgs["p95"], avgs["p99"], avgs["max"], avgs["mops"]]
print(",".join(cols))
PYEOF
    done
}
