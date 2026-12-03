# Grid: A Multi-Dimensional MLFQ Scheduler — Design Specification

## System Overview

The Grid Scheduler is a Linux CPU scheduler built on eBPF and the `sched_ext` (`scx`) framework. It evolves traditional Multilevel Feedback Queue (MLFQ) scheduling by decoupling execution time slice length from process latency requirements into an orthogonal, multi-dimensional dispatch grid.

The design eliminates rigid scalar priorities by decomposing task behavior across two independent axes:
1. **Time-Slice Axis (X-Axis):** Dynamically adjusts allotted CPU execution duration based on runtime execution behavior.
2. **Latency-Target Axis (Y-Axis):** Dynamically classifies task latency sensitivity based on kernel sleep and synchronization system call patterns.

---

## Grid Geometry & Data Structures

### Two-Dimensional Dispatch Queue Matrix

Each CPU maintains an $8 \times 8$ matrix consisting of 64 discrete eBPF Dispatch Queues (DSQs). A queue cell at row index $i \in [0, 7]$ and column index $j \in [0, 7]$ binds tasks to latency requirement $l_i$ and time slice duration $t_j$.

| Dimension   | Axis   | Index Range    | Managed Property            | Policy Engine                          |
| :---------- | :----- | :------------- | :-------------------------- | :------------------------------------- |
| **Columns** | X-Axis | $j \in [0, 7]$ | Time Slice Duration ($t_j$) | Execution Time Feedback ($T$ vs $t_c$) |
| **Rows**    | Y-Axis | $i \in [0, 7]$ | Latency Target ($l_i$)      | Syscall Tracepoint Flag Analysis       |

### DSQ Identifier Encoding

DSQ identifiers are 64-bit integers (`dsq_id_t`) uniquely identifying the target CPU and grid cell:

$$\text{dsq\_id} = (\text{cpu} \ll 6) \mid (i \ll 3) \mid j$$

* **CPU Identifier:** Bits $[63 \dots 6]$ encode the processor ID ($\text{cpu} \in [0, 1023]$).
* **Grid Coordinate Index:** Bits $[5 \dots 0]$ encode the linear cell index $\text{coord} = (i \ll 3) \mid j \in [0, 63]$.
* **Row Index ($i$):** Bits $[5 \dots 3]$ encode row $i \in [0, 7]$.
* **Column Index ($j$):** Bits $[2 \dots 0]$ encode column $j \in [0, 7]$.

### Grid State Summary Bitmap

To eliminate non-deterministic queue iteration within eBPF scheduling hot-paths, the active state of all 64 queues is aggregated into a single 64-bit unsigned integer bitmap (`u64 summary`).

* **Bit Encoding:** Each bit $k \in [0, 63]$ in `summary` corresponds to queue cell $(i, j)$ where $k = i \times 8 + j$.
* **Bit Value:** A bit set to `1` indicates that queue $(i, j)$ contains at least one runnable task; a bit set to `0` indicates an empty queue.
* **Row & Column Bitmasks:** Precomputed bitmask lookup arrays (`grid_row_masks[8]` and `grid_col_masks[8]`) allow instant single-instruction row-level and column-level occupancy checks without bit-shifting loops.

### State Tracking & Metadata Structures

```c
struct row_metadata {
    s32 deficit;         /* Accumulated Deficit Round Robin credit */
    u32 next_col_sched;  /* Intra-row round-robin column pointer (0..7) */
};

struct cpu_state {
    grid_summary_t summary;               /* 64-bit occupancy bitmap */
    u32 total_tasks;                      /* Total runnable tasks in this CPU's grid */
    struct row_metadata rows[8];          /* Per-row DRR state and RR pointers */
    u32 task_counters[64];                /* Exact runnable task count per DSQ cell */
    u32 next_row_sched;                   /* Inter-row DRR cursor pointer (0..7) */
    u32 active_row_p1;                    /* Running row + 1 (0 = idle), written locally / read atomically */
    u32 prio_streak;                      /* Consecutive priority-row dispatches on local CPU */
};

struct task_metadata {
    bool on_queue;                        /* True if task is currently inside a DSQ */
    dsq_id_t dsq_id;                      /* Current or last assigned DSQ ID */
    u64 enqueue_time;                     /* Nanosecond timestamp when enqueued */
    u64 timeslice_start;                  /* Nanosecond timestamp when execution began */
    u64 timeslice_duration;               /* Assigned timeslice quantum (ns) */
    u32 sleep_flag;                       /* Syscall classification flag */
};
```

### Atomic Synchronization & Concurrency Invariants

To avoid phantom occupancy bits, counter underflows, and race conditions between concurrent enqueues, dispatches, remote work stealing, and task placement:

1. **Strict Enqueue Ordering:** In `grid_enqueue`, tasks are physically inserted into the kernel DSQ via `scx_bpf_dsq_insert` **before** the occupancy bit is set in `state->summary`. This guarantees that any core observing a set bit in `summary` will never encounter an empty DSQ.
2. **Atomic Counter-First Update:** When setting occupancy, `cpu_state_enq_task` increments `task_counters[coord]` and `total_tasks` using atomic additions (`__sync_fetch_and_add`) before asserting the bit in `summary` (`__sync_fetch_and_or`).
3. **Underflow-Safe Atomic Dequeue with Double-Check:** `cpu_state_deq_task` decrements `task_counters[coord]` and `total_tasks` using atomic Compare-And-Swap (`__sync_val_compare_and_swap`) loops. When the cell counter transitions from $1 \to 0$, it atomically clears the bit in `summary` (`__sync_fetch_and_and`). It then performs a double-check on `task_counters[coord] > 0`: if a concurrent enqueue incremented the counter in the interleaved window, the bit is immediately reasserted to heal the bitmap.
4. **Local-Only Row & Streak Mutation:** Per-row scheduling state (`rows[row].deficit` and `rows[row].next_col_sched`) and `prio_streak` are exclusively mutated by the local CPU in `grid_dispatch`. Remote CPUs executing `cpu_state_deq_task` during work stealing or re-enqueue cleanup only touch atomic counters (`task_counters`, `total_tasks`, `summary`) and never write to `rows` or `prio_streak`, completely eliminating cross-CPU data races on DRR deficits and streak counters.
5. **Cross-CPU Read Safety:** In cross-core operations (`grid_select_cpu`, `grid_enqueue`, and `try_work_steal`), remote metrics (`total_tasks`, `summary`, `active_row_p1`) are loaded using atomic relaxed reads (`READ_ONCE`) and updated locally via `WRITE_ONCE` or atomic RMW instructions, preventing compiler tearing and cache incoherencies.
6. **Idle Direct-Dispatch Isolation:** When `grid_select_cpu` direct-dispatches a waking task to `SCX_DSQ_LOCAL`, `task_metadata->on_queue` stays `false` and the target CPU's custom grid DSQs (`summary`, `task_counters`, `total_tasks`) are left untouched, preserving exact DSQ occupancy consistency.

---

## User-Space Configuration Interface

The user-space launching application (`src/sched.c`), built with `libbpf` and `scx` helper libraries, configures kernel-side scheduling parameters at startup via eBPF maps and provides observability channels.

### Configuration Vectors

The scheduler exposes three key configuration vectors across the 8 rows and 8 columns:

| Parameter Vector          | Symbol | Dimensions                    | Description & Unit                                        | Default Progression                                   |
| :------------------------ | :----- | :---------------------------- | :-------------------------------------------------------- | :---------------------------------------------------- |
| **Target Latency Vector** | $l_i$  | Row Array ($i \in [0, 7]$)    | Maximum latency threshold assigned to row $i$ ($\mu$s)     | $\{250, 500, 1000, 2000, 4000, 8000, 16000, 32000\}$ ($250\,\mu\text{s}$ to $32\,\text{ms}$) |
| **Time Slice Vector**     | $t_j$  | Column Array ($j \in [0, 7]$) | Allotted CPU execution quantum assigned to column $j$ ($\mu$s) | $\{1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000\}$ ($1\,\text{ms}$ to $128\,\text{ms}$) |
| **DRR Quantum Vector**    | $q_i$  | Row Array ($i \in [0, 7]$)    | Deficit Round Robin replenishment quantum for row $i$ ($\mu$s) | $\{512000, 384000, 256000, 192000, 128000, 96000, 64000, 32000\}$ ($512\,\text{ms}$ down to $32\,\text{ms}$) |

### Command-Line Arguments

* `-l <file>`: Load custom Target Latency Vector from file.
* `-q <file>`: Load custom Time Slice Vector from file.
* `-d <file>`: Load custom DRR Quanta Vector from file.
* `-o <file>`: Stream discrete scheduling event log to a structured text file with decomposed `(cpu, row, col)` coordinates.
* `-t`: Launch interactive full-screen `ncurses` Terminal User Interface (TUI).
* `-h`: Display usage help and exit.

---

## Core Scheduling & Dispatch Policies

### Time Slice Length Policy (X-Axis Feedback)

When a task completes an execution turn on a CPU (descheduled or preempted), the scheduler measures actual execution time $T = t_{\text{stop}} - t_{\text{start}}$ against assigned timeslice $t_c$ (where $c$ is the current column index). The next column assignment is computed as follows:

1. **Demotion (Rightward Shift):** If $T \ge t_c$, the task consumed its full quantum (CPU-bound). The next column assignment is:
   $$c_{next} = \min(c + 1, \text{NR\_COLS} - 1)$$
2. **Promotion (Leftward Shift):** If $!runnable$ (task voluntarily yielded / blocked) and $T < \frac{t_c}{2}$, the task yielded early (interactive / I/O-bound). The next column assignment is:
   $$c_{next} = \max(c - 1, 0)$$
3. **Retention (No Shift):** If the task was preempted early while still runnable, or consumed execution time between $\left[\frac{t_c}{2}, t_c\right)$, it retains its column:
   $$c_{next} = c$$

### Latency Requirement Policy (Y-Axis Classification)

Row placement $i$ is determined dynamically by tracking blocking system calls via eBPF tracepoints.

#### Tracepoint Flag Classification

| Sleep Flag Enum       | Value | Assigned Row | Intercepted System Calls                                  | Latency Characterization        |
| :-------------------- | :---- | :----------- | :-------------------------------------------------------- | :------------------------------ |
| **SLEEP_FLAG_FUTEX**  | 1     | Row 0        | `sys_enter_futex`, `sys_enter_futex_waitv`                | Critical lock / synchronization |
| **SLEEP_FLAG_POLL**   | 2     | Row 1        | `sys_enter_epoll_wait`, `sys_enter_poll`, `select`, etc.  | Interactive event multiplexing  |
| **SLEEP_FLAG_READ**   | 3     | Row 2        | `sys_enter_read`, `sys_enter_pread64`, `readv`, etc.      | Blocking read I/O               |
| **SLEEP_FLAG_WRITE**  | 4     | Row 3        | `sys_enter_write`, `sys_enter_pwrite64`, `writev`, etc.   | Blocking write I/O              |
| **SLEEP_FLAG_NONE**   | 0     | Row 3        | Default row (`DEFAULT_ROW = 3`)                           | Unclassified / initial tasks    |
| **SLEEP_FLAG_SLEEP**  | 5     | Row 5        | `sys_enter_nanosleep`, `sys_enter_clock_nanosleep`        | Explicit timed delay            |
| **SLEEP_FLAG_OTHER**  | 6     | Row 6        | Other unclassified blocking system calls                  | Miscellaneous sleep             |
| **SLEEP_FLAG_MAX**    | 7     | Row 7        | Sentinel / CPU-bound baseline                             | Lowest latency priority         |

#### Lifecycle Ingestion
1. **Unified Syscall Entry (`grid_sys_enter`):** A single consolidated `tp_btf/sys_enter` tracepoint handler switches across `futex`, `poll`/`epoll`/`select`, `read`, `write`, and `nanosleep` syscalls to set `meta->sleep_flag` with one per-syscall BPF invocation.
2. **Task Wakeup:** When the task wakes up (`enq_flags & SCX_ENQ_WAKEUP`), `grid_enqueue` (or `grid_select_cpu` on the idle fast path) consumes `meta->sleep_flag`, translates it via `sleep_flag_to_row[flag]`, assigns row $i$, and resets `meta->sleep_flag = SLEEP_FLAG_NONE`.
3. **Preemption / Expiration:** If a task stops while still runnable (preempted or timeslice expired), it retains its row assignment (`old_row`), keeping X-axis slice feedback orthogonal to Y-axis latency urgency.

### Multi-Tier Fairness Engine

To prevent task starvation and comply with eBPF's strict 30-second runnable task timeout, the scheduler enforces a dual-tier fairness mechanism:

```
[ grid_dispatch ]
       │
       ▼
 ┌───────────────┐        Yes        ┌──────────────────────────────────┐
 │ summary == 0? ├──────────────────►│ prio_streak = 0; try_work_steal  │
 └───────┬───────┘                   └──────────────────────────────────┘
         │ No
         ▼
 ┌────────────────────────────────────────────────────────────┐
 │  Bounded Priority Streak (Rows 0..2, prio_streak < 4):     │
 │  If any latency-critical row is active & fits deficit:     │
 │    Dispatch immediately; prio_streak += 1                  │
 └────────────────────────┬───────────────────────────────────┘
                          │ Otherwise (streak exhausted / empty)
                          ▼
 ┌────────────────────────────────────────────────────────────┐
 │  Inter-Row Fairness: Deficit Round Robin (DRR)             │
 │  Iterate rows from next_row_sched:                         │
 │    deficit[row] = min(deficit[row] + q[row], MAX_DEFICIT)  │
 └────────────────────────┬───────────────────────────────────┘
                          │
                          ▼
 ┌────────────────────────────────────────────────────────────┐
 │  Intra-Row Fairness: Standard Round Robin (RR)             │
 │  Scan cols from next_col_sched:                            │
 │    Check if bit set AND deficit[row] >= cost (slices[col]) │
 └────────────────────────┬───────────────────────────────────┘
                          │
                          ▼
                  Dispatch Task:
            scx_bpf_dsq_move_to_local()
            deficit[row] -= cost (clear to 0 if row now empty)
            next_col_sched = (col + 1) % 8
            (DRR turn: prio_streak = 0; next_row_sched = (row + 1) % 8)
```

#### Inter-Row Fairness: Deficit Round Robin (DRR)
* Rows $i \in [0, 7]$ are scheduled using Deficit Round Robin.
* Each non-empty row is credited with quantum $q_i$:
  $$\text{deficit}_i \leftarrow \text{deficit}_i + q_i$$
* **Deficit Bounding Rule:** In a single-task-per-dispatch CPU scheduler, deficit accumulation is capped to prevent deficit runaway and CPU hoarding:
  $$\text{deficit}_i \le q_i + t_{\max}$$
  where $t_{\max} = \text{slices}[7] = 128000\,\mu\text{s}$ ($128\text{ ms}$).
* **Scheduling Condition:** A row can schedule a task in column $j$ if $\text{deficit}_i \ge t_j$. Upon dispatch, $\text{deficit}_i \leftarrow \text{deficit}_i - t_j$.
* **Inter-Row Cursor:** On dispatch, `state->next_row_sched = (row + 1) % 8`. If all DRR iterations finish without a dispatch, `next_row_sched` is advanced to guarantee forward progress across rounds.

#### Intra-Row Fairness: Standard Round Robin (RR)
* Within a single row $i$, the scheduler performs standard Round Robin scheduling across the 8 column queues ($j=0 \dots 7$).
* The search starts from `cpu_state_row_metadata(state, row).next_col_sched`.
* Upon a successful dispatch at column $j$, the intra-row pointer is advanced:
  $$\text{next\_col\_sched} = (j + 1) \pmod 8$$

### Task Lifecycle & Preemption Rules

1. **Initial Task Placement & Idle Fast Path (`grid_select_cpu`):**
   * Triggered when a task wakes up or is newly created/forked.
   * Reads `p->cpus_ptr` once before CPU probing to avoid per-CPU `BPF_CORE_READ` overhead.
   * **Idle Fast Path (`SCX_DSQ_LOCAL`):** Checks `prev_cpu` first via `scx_bpf_test_and_clear_cpu_idle(prev_cpu)` (when permitted by the pre-read affinity mask) to preserve cache locality, falling back to `scx_bpf_pick_idle_cpu(p->cpus_ptr, 0)`. When an idle CPU is claimed and `!task_metadata->on_queue`, prepares `task_metadata` (DSQ coordinates, Y-axis `sleep_flag` classification, `timeslice_duration`, `enqueue_time`, `on_queue = false`) and direct-dispatches the task into the kernel's `SCX_DSQ_LOCAL` via `scx_bpf_dsq_insert`, bypassing grid DSQ insertion, atomic bitmap/counter updates, and `grid_dispatch`.
   * **Least-Loaded Grid Fallback:** Only when no idle CPU is available, scans online CPUs starting from `prev_cpu` (checking the pre-read affinity mask inline) to select the CPU with the fewest combined active and queued tasks:
     $$\text{target\_cpu} = \arg\min_{c \in \text{cpus\_allowed}(p)} \left(\text{state}_c\to\text{total\_tasks} + \mathbb{1}[\text{state}_c\to\text{active\_row\_p1} > 0]\right)$$
   * **Cache Locality Tie-Breaking & Atomic Read:** Starting the ring probe at `prev_cpu` keeps ties on the previous CPU, reading each candidate core's `total_tasks` and `active_row_p1` with `READ_ONCE` so an idle DSQ on a busy core does not falsely tie with an unoccupied core.
2. **Deschedule Event (`grid_stopping`):**
   * Clears `state->active_row_p1 = 0` via `WRITE_ONCE` on the local CPU.
   * Computes actual execution duration $T = \text{now} - \text{timeslice\_start}$.
   * Applies X-axis feedback to compute $c_{next}$ and updates `dsq_id` on the local CPU.
   * Unconditionally reports `EVENT_TASK_STOPPING` (including `runnable`), and also reports `EVENT_TASK_PREEMPT` when `runnable` is true.
3. **Enqueue Event (`grid_enqueue`):**
   * Resolves target CPU: reads `scx_bpf_task_cpu(p)` (the CPU selected by `grid_select_cpu`).
   * If `task_metadata->on_queue` is already true (re-enqueue without dequeue), handles state consistency via `cpu_state_deq_task` on `prev_cpu`.
   * Prepares DSQ coordinates, consumes `sleep_flag` on wakeups (`SCX_ENQ_WAKEUP`), sets `timeslice_duration` ($t_c = \text{slices}[c] \times 1000\text{ ns}$), inserts the task into the target CPU's grid DSQ via `scx_bpf_dsq_insert(p, dsq, t_c, 0)`, and updates `cpu_state` counters/bitmap via `cpu_state_enq_task`.
   * **Remote Core Wakeup (Anti-Thrashing):** If `target_cpu != bpf_get_smp_processor_id()`, reads `remote_active = READ_ONCE(state->active_row_p1)`:
     * Sends a preemptive IPI via `scx_bpf_kick_cpu(target_cpu, SCX_KICK_PREEMPT)` only if the waking task is strictly more latency-urgent than the task currently executing on `target_cpu` (`remote_active > 0 && wake_row < remote_active - 1`).
     * Otherwise (if `target_cpu` is idle or executing an equal/higher-priority row), sends `scx_bpf_kick_cpu(target_cpu, 0)` so peers of equal urgency do not preempt-thrash each other.
   * Evaluates Wakeup Preemption for locally enqueued tasks.
4. **Wakeup Preemption Trigger:**
   * When a waking task is enqueued on the local core with target latency $l_{\text{wake}}$ and row $i_{\text{wake}}$:
   * Evaluates the currently executing task `curr` on that CPU.
   * Issues preemption (`scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT)`) if and only if:
     $$(i_{\text{wake}} < i_{\text{curr}}) \quad \land \quad (T_{\text{elapsed}} \ge T_{\text{min\_preempt}}) \quad \land \quad (T_{\text{rem}} > l_{\text{wake}})$$
     where $T_{\text{elapsed}} = \text{now} - t_{\text{curr\_start}}$, $T_{\text{min\_preempt}} = 250\,\mu\text{s}$ (`MIN_PREEMPT_EXEC_NS`), $T_{\text{rem}} = t_{\text{curr\_slice}} - T_{\text{elapsed}}$, and $l_{\text{wake}} = \text{latency}[i_{\text{wake}}] \times 1000\text{ ns}$. Requiring strict row superiority ($i_{\text{wake}} < i_{\text{curr}}$) and a minimum execution floor prevents same-row ping-pong preemption while protecting latency targets against lower-urgency tasks.
5. **Dispatch Event (`grid_dispatch`):**
   * If `state->summary == 0`, resets `prio_streak = 0` and invokes `try_work_steal`.
   * **Bounded Priority Streak (`MAX_PRIO_STREAK = 4`):** When `state->prio_streak < MAX_PRIO_STREAK` and any latency-critical row $i \in [0, \text{DEFAULT\_ROW}-1]$ is active, scans Rows `0..2` ahead of `next_row_sched` (replenishing deficit up to `DRR_MAX_DEFICIT` if needed) so wakeup preemptions dispatch immediately without waiting behind lower-row slices. Increments `prio_streak += 1`.
   * **Fair DRR Fallback:** Whenever `prio_streak >= MAX_PRIO_STREAK` or Rows `0..2` cannot supply a task, iterates across all rows `0..7` starting from `state->next_row_sched` via DRR inter-row selection and RR intra-row selection, resetting `prio_streak = 0` and advancing `next_row_sched = (row + 1) % 8`.
   * Moves task to CPU local queue via `scx_bpf_dsq_move_to_local(dsq)`.
   * Deducts cost from row deficit, decrements counters via `cpu_state_deq_task` (resetting the row's deficit to `0` if that row becomes empty), advances `next_col_sched`, and reports `EVENT_TASK_DISPATCH`.
6. **Running Event (`grid_running`):**
   * Records execution start timestamp: `timeslice_start = bpf_ktime_get_ns()`.
   * Clears `on_queue = false`.
   * Re-associates `dsq_id` with local processor ID, records `WRITE_ONCE(state->active_row_p1, row + 1)`, and reports `EVENT_TASK_RUNNING`.

---

## Multi-Core Load Balancing: Push Placement & Pull Stealing

The scheduler enforces a complementary dual-strategy load balancing architecture:
1. **Push Placement (`grid_select_cpu`):** Proactively places waking and newly spawned processes onto the least-loaded CPU grid, preventing initial core clustering.
2. **Pull Stealing (`try_work_steal`):** Reactively allows idle cores to steal work from busy cores when their own grids run empty.

### Full-Topology Ring Probe (Work Stealing)

* **Traversal:** The idle core probes remote cores in round-robin sequence starting from $(\text{cpu} + 1) \pmod N$ across all online cores ($N = \text{nr\_cpus}$, bounded to 64).
* **Work-Conserving Steal Threshold:** The probing core checks `READ_ONCE(remote->total_tasks)` and `READ_ONCE(remote->active_row_p1)` in lockless relaxed reads. Empty remote cores (`total_tasks == 0`) are skipped immediately, and cores with a single queued task are skipped only when idle (`total_tasks < WORK_STEAL_MIN_TASKS && active_row_p1 == 0`), where `WORK_STEAL_MIN_TASKS = 2`. Whenever the remote core is actively executing another task (`active_row_p1 > 0`) or holds 2+ queued tasks, an idle CPU may steal queued work without breaking work conservation.
* **Lower-Urgency-First & Rightmost-Column Stealing:** When probing an eligible remote core with `remote->summary != 0`, queue scanning checks `remote->summary` from Row 7 upward through Row 0 and from Column 7 downward through Column 0 (via `summary` bits alone, without reading `remote->rows`), offloading longer-slice / lower-urgency batch work first so busy cores keep cache-warm, short-slice interactive tasks locally while respecting cross-CPU data isolation.
* **Bounded Verifier Complexity:** To guarantee that the BPF program stays well within the kernel's 1,000,000 instruction verification limit:
  * In both `try_work_steal` and `grid_dispatch`, cell discovery (target row and column determination) is decoupled from kernel dispatch. Candidate coordinates are identified first via pure bitwise mask evaluation and integer comparisons with zero helper calls in loops.
  * Helper calls (`scx_bpf_dsq_move_to_local`), atomic decrements (`cpu_state_deq_task`), and ring buffer event submissions are executed at a single site outside the loops, eliminating combinatorial branch explosion in the BPF verifier.
  * Atomic counter updates in `cpu_state_deq_task` use single-instruction atomic operations rather than bounded CAS retry loops.
* **Affinity-Preserving Stealing:**
  * Work stealing extracts tasks using `scx_bpf_dsq_move_to_local(remote_dsq)`.
  * If the task at the head of a remote DSQ has CPU affinity restrictions that prevent execution on the stealing core, `scx_bpf_dsq_move_to_local` returns `false`.
  * The remote core's summary bit is **never** cleared upon a failed steal; only `cpu_state_deq_task` on successful removal clears bits.
* **Non-Interfering Cursor:** Stealing cores execute `cpu_state_deq_task` on the remote core to maintain precise queue counts, but do not alter the remote core's internal `next_row_sched` or DRR deficit counters.

---

## Telemetry & User-Space Observability

The scheduler incorporates a dedicated observability pipeline for telemetry, live TUI monitoring, and post-mortem analysis.

### Discrete Event Ring Buffer (`grid_events`)

An eBPF ring buffer map (`grid_events`, 256 KB) streams discrete scheduling events to user space:

| Event Type                 | Description                                      | Payload Fields                                            |
| :------------------------- | :----------------------------------------------- | :-------------------------------------------------------- |
| `EVENT_TASK_ENQUEUE`       | Task enqueued to a custom grid DSQ               | `pid`, `old_dsq`, `new_dsq`, `timestamp`                  |
| `EVENT_TASK_DISPATCH`      | Task dispatched from custom DSQ to local DSQ     | `pid`, `dsq`, `timestamp`                                 |
| `EVENT_TASK_CANCELLED`     | Task dequeued before dispatch (e.g., killed)     | `pid`, `dsq`, `timestamp`                                 |
| `EVENT_TASK_PREEMPT`       | Task preempted by a waking latency-critical task | `pid`, `dsq`, `victim_pid`, `timestamp`                   |
| `EVENT_TASK_MIGRATE`       | Task stolen from remote CPU via work stealing    | `pid`, `src_cpu`, `dst_cpu`, `dsq`, `timestamp`          |
| `EVENT_TASK_RUNNING`       | Task began executing on a CPU                    | `pid`, `dsq`, `timestamp`                                 |
| `EVENT_TASK_STOPPING`      | Task stopped executing on a CPU                  | `pid`, `runnable`, `dsq`, `timestamp`                     |
| `EVENT_SCHED_START`        | Scheduler initialized and attached               | `timestamp`                                               |
| `EVENT_SCHED_END`          | Scheduler detached and terminated                | `timestamp`                                               |

### Interactive Terminal User Interface (TUI)

When invoked with `-t`, the user-space loader initializes an interactive `ncursesw` interface rendering real-time scheduler state:

* **Page 0 — Live Event Log:** Displays streaming telemetry events with timestamps, event types, decomposed DSQ coordinates, and PID annotations. Supports vertical scrolling.
* **Page 1 — System Overview:** Summary table across all CPUs displaying active task counts, occupancy status, and a full 64-bit binary representation of each core's `summary` bitmap.
* **Pages $2 \dots (N+1)$ — Per-CPU Grid Inspector:** Comprehensive inspection card for each individual CPU rendering:
  * Total tasks in local grid.
  * Next inter-row DRR cursor (`next_row_sched`).
  * 64-bit summary bitmap string.
  * Full $8 \times 8$ matrix grid showing individual cell queue depths (color-coded for active queues), row task totals, current row DRR deficits, and intra-row column cursors (`next_col_sched`).

### File Event Logging (`-o`)

When invoked with `-o <filename>`, every ring buffer event is written out with timestamp, event name, and decomposed DSQ parameters:
```
EVENT [38223020220736]: TASK_ENQUEUE    pid=10069 new_dsq=0x1b (cpu=0, row=3, col=3)
EVENT [38223020230811]: TASK_DISPATCH   pid=0 dsq=0x1b (cpu=0, row=3, col=3)
EVENT [38223020333870]: TASK_MIGRATE    pid=0 src_cpu=0 dst_cpu=1 dsq=0x1b (target_cpu=0, row=3, col=3)
```

---

## Implementation State Machine & Invariants

### State Machine Lifecycle

```
             ┌────────────────────────────────────────────────────────────────────────┐
             │                                                                        │
             ▼                                                                        │
      [ WAKEUP / FORK ]                                                               │
             │                                                                        │
             ▼                                                                        │
      grid_select_cpu() ──► (Idle CPU: SCX_DSQ_LOCAL direct-dispatch) ──────────────┐
             │                                                                        │
             ▼ (All CPUs busy)                                                        │
      grid_enqueue() ──► scx_bpf_dsq_insert() ──► cpu_state_enq_task() ──► [kick_cpu] │
             │                                                                        │
             ▼                                                                        │
      [ RUNNABLE IN DSQ ] ◄─────────────────┐                                         │
             │                              │                                         │
             ▼                              │                                         │
      grid_dispatch() / try_work_steal()    │                                         │
             │                              │                                         │
             ▼                              │                                         │
      scx_bpf_dsq_move_to_local()           │                                         │
      cpu_state_deq_task()                  │                                         │
             │                              │                                         │
             ├──────────────────────────────┼─────────────────────────────────────────┘
             ▼
      grid_running()                        │                                         │
             │                              │                                         │
             ▼                              │                                         │
      [ EXECUTING ON CPU ]                  │                                         │
             │                              │                                         │
             ▼                              │                                         │
      grid_stopping()                       │                                         │
             │                              │                                         │
             ├──────── (Preempted / Expired)┘                                         │
             │                                                                        │
             └──────── (Blocked / Sleeping) ──────────────────────────────────────────┘
```

### Core Invariants

1. **Bitmap Consistency:** Bit $(i \times 8 + j)$ in `state->summary` is set to `1` if and only if `task_counters[i * 8 + j] > 0`.
2. **Total Count Consistency:** For any CPU state, `total_tasks` equals the sum of all 64 elements in `task_counters`.
3. **Queue Insertion Before Visibility:** A task is always inserted into `scx_bpf_dsq_insert` before `summary` or `task_counters` indicate occupancy.
4. **Bounded DRR Deficit:** For all rows $i \in [0, 7]$, $\text{deficit}_i \in [0, q_i + 128000]$ ($\mu$s). Deficit is strictly 0 whenever row $i$ has no runnable tasks.
5. **Work Stealing Safety:** A core failing to steal a task due to CPU affinity never mutates the target CPU's summary bitmap or DRR deficit.
6. **Cross-CPU Isolation & Data Race Freedom:** Remote cores performing initial placement (`grid_select_cpu`), work stealing (`try_work_steal`), or remote enqueues (`grid_enqueue`) operate strictly on atomic fields (`total_tasks`, `task_counters`, `summary`, `active_row_p1`) using `READ_ONCE` and atomic RMW instructions (`active_row_p1` is only written by its owning local CPU via `WRITE_ONCE`). Remote cores never mutate or read another CPU's private DRR/streak scheduling state (`rows`, `next_row_sched`, `prio_streak`), and `SCX_DSQ_LOCAL` fast-path dispatches leave grid DSQ counters and bitmaps untouched.
