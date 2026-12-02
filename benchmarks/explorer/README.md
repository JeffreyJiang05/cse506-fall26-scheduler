# Grid Explorer Demo (`explorer`)

## 1. Purpose

`explorer` is an interactive demonstration program designed to show that a single process moves dynamically across `scx_grid`'s $8 \times 8$ dispatch matrix in response to its runtime behavior. Rather than rushing through every cell in a fraction of a second, `explorer` walks through **5 clear, observable stages** and dwells in each showcased cell (default: `750 ms` per cell via `-d`) so transitions are easy to watch in real time inside `grid_sched`'s TUI (`-t`) or event logs (`-o`).

---

## 2. How `explorer` Drives Scheduler State Transitions

Under `scx_grid` ([src/bpf/grid.bpf.c](../../src/bpf/grid.bpf.c) and [include/types.h](../../include/types.h)), a newly created task begins at `(Row 3, Col 3)` (`DEFAULT_ROW = 3`, `DEFAULT_COL = 3`) and updates its position across two independent axes:

### A. Y-Axis Moves (Latency Rows `0..7`)

1. **Syscall Tracepoint Classification (`sleep_flag_to_row`):**
   Blocking on specific syscalls sets `sleep_flag` via `tp_btf/sys_enter`; on wakeup (`SCX_ENQ_WAKEUP`), `grid_enqueue` moves the task to the corresponding row while preserving its current column:

   | Target Row | Blocking Syscall Used | Kernel Tracepoint Flag |
   | :--- | :--- | :--- |
   | **Row 0** | `SYS_futex` (`FUTEX_WAIT_PRIVATE`, woken by `waker` thread) | `SLEEP_FLAG_FUTEX` |
   | **Row 1** | `SYS_poll` (timed wait on empty pipe) | `SLEEP_FLAG_POLL` |
   | **Row 2** | `SYS_read` (empty pipe, woken by `waker` writing 1 byte) | `SLEEP_FLAG_READ` |
   | **Row 3** | `SYS_write` (full pipe, woken by `waker` draining buffer) | `SLEEP_FLAG_WRITE` |
   | **Row 5** | `SYS_nanosleep` (timed sleep) | `SLEEP_FLAG_SLEEP` |

2. **Demotion-Only Rows (`Row 4`, `Row 6`, `Row 7`):**
   When a task consumes its full timeslice while still runnable (`T >= t_c && runnable == true`), `grid_stopping` penalizes both axes diagonally:
   $$(r, c) \longrightarrow (\min(r + 1, 7),\; \min(c + 1, 7))$$

### B. X-Axis Moves (Timeslice Columns `0..7`)

`explorer` controls its horizontal column inside `grid_stopping` by varying how much CPU work it performs before blocking:

1. **Move Left (`col -> max(col - 1, 0)`):** Block immediately ($T < t_c / 2$).
2. **Retain Column (`col -> col`, Dwelling / Vertical Row Jump):** Burn **$75\%$ of $t_c$** ($\frac{t_c}{2} \le T < t_c$) and then block via the target syscall, changing only `row` (or repeating cycles to stay in the current cell during a dwell period).
3. **Move Diagonally Right-Down (`(row, col) -> (row + 1, col + 1)`):** Burn CPU continuously until the kernel preempts the task at timeslice expiration ($T \ge t_c, \text{runnable} = \text{true}$).

---

## 3. Five-Stage Demo Tour

Each pass walks through 5 stages sampling all 8 rows (`R0..R7`) and all 8 columns (`C0..C7`):

1. **Stage 1 — Interactive Promotion (`(3,3) -> (0,2) -> (0,1) -> (0,0)`):**
   Performs fast `SYS_futex` cycles to step left to Column 0 (`1 ms` slice) in Row 0 (highest latency priority), then dwells in `(0, 0)`.
2. **Stage 2 — Syscall Classification (`(1,0) -> (2,0) -> (3,0) -> (5,0)`):**
   Keeps `col = 0` while cycling through `poll`, `read`, `write`, and `nanosleep`, dwelling in each row before resetting to `(3, 0)`.
3. **Stage 3 — CPU-Bound Staircase Demotion (`(3,0) -> (4,1) -> (5,2) -> (6,3) -> (7,4) -> (7,5) -> (7,6) -> (7,7)`):**
   Stops sleeping and runs continuous CPU computation. Full slice expirations march the task diagonally into demotion-only Rows `4`, `6`, and `7`, dwelling in `(7, 7)` (`128 ms` slice).
4. **Stage 4 — Orthogonal Workload (`(0,7) -> (1,7) -> (2,7)`):**
   Consumes `~75%` of its `128 ms` slice before blocking on `futex`, `poll`, and `read`, demonstrating how `scx_grid` keeps a compute-heavy task in Column 7 (`128 ms` slice) while placing it in high-priority latency Rows `0..2`.
5. **Stage 5 — Interactive Recovery (`(0,6) -> (0,5) -> ... -> (0,0)`):**
   Drops CPU burst work and yields early via `futex`, stepping back column-by-column to `(0, 0)`.

---

## 4. Thread Topology

- **`explorer` (Main Thread, `PID == TID`):** Executes the 5-stage demo tour pinned to `-c <cpu>` (default: CPU 0).
- **`waker` Thread:** Pinned to a neighboring CPU (`(cpu + 1) % nr_cpus`) to wake `explorer` from `SYS_futex`, `SYS_read`, and `SYS_write` calls cleanly.
- **`buddy` Thread (optional, disable with `-B`):** Pinned to the same CPU as `explorer` with zero voluntary sleeps. It settles in `(Row 7, Col 7)` and ensures full timeslice expirations trigger a real context switch (`ru_nivcsw++`).

---

## 5. Building and Running

```bash
# Build standalone
make -C benchmarks/explorer
```

| Option | Argument | Default | Description |
| :--- | :--- | :--- | :--- |
| `-c` | `<cpu>` | `0` | Pin `explorer` and `buddy` to `<cpu>` (`-1` to disable pinning). |
| `-d` | `<ms>` | `750` | Dwell duration per showcased cell in milliseconds (increase e.g. `-d 1500` for slower demos). |
| `-q` | `<s0:..:s7>` | `1000:2000:4000:8000:16000:32000:64000:128000` | Timeslices (`us`) for Columns `0..7` (match `grid_sched -q`). |
| `-i` | `<loops>` | `1` | Number of demo tour passes (`-i 10` for continuous demo). |
| `-B` | *(flag)* | enabled | Disable co-scheduled `buddy` thread. |
| `-v` | *(flag)* | disabled | Print every individual dwell repeat cycle. |
| `-Q` | *(flag)* | disabled | Quiet mode (print summary matrix only). |
| `-h` | *(flag)* | disabled | Show usage help and exit. |

### Live Demo Setup

1. Start `grid_sched` in TUI mode (`-t`) or log mode (`-o events.log`):
   ```bash
   sudo ./bin/grid_sched -t
   ```
   *(Switch to Page 0 for the live event stream or Page 2 for CPU 0's $8 \times 8$ grid view.)*
2. Run `explorer` in another terminal:
   ```bash
   ./benchmarks/explorer/explorer -d 1000
   ```
