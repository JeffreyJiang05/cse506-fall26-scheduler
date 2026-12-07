/* Grid scheduler — Multi-Dimensional MLFQ
 *
 * Implements the full Design.md specification:
 *   - 8×8 per-CPU dispatch grid with summary bitmap
 *   - X-axis time-slice feedback (promote / demote / retain)
 *   - Y-axis latency classification via syscall tracepoint flags
 *   - Deficit Round Robin (inter-row) + Round Robin (intra-row) dispatch
 *   - Wakeup preemption based on latency target vs remaining slice
 *   - Multi-core work stealing when local grid is empty
 *   - Ring-buffer telemetry event channel
 */

#include <scx/common.bpf.h>

#include "types.h"
#include "stats.bpf.h"

#include "debug.bpf.h"

char _license[] SEC("license") = "GPL";
UEI_DEFINE(uei);

// *========================== Useful Macros ==========================* //

#define DRR_MAX_ITERATIONS 2
#define MAX_PRIO_STREAK 4                      /* Max consecutive priority-row dispatches before DRR */
#define WORK_STEAL_MAX_CPUS 4                  /* Max CPUs to probe during work stealing */
#define WORK_STEAL_MIN_TASKS 2                 /* Minimum queued tasks on remote CPU before stealing */
#define MIN_PREEMPT_EXEC_NS (250ULL * NS_PER_US) /* Min elapsed execution time before wakeup preemption */

/**
 * Assigns the task to a specific CPU. Updates the task_metadata->dsq_id
 * to include the given processor ID.
 */
#define task_metadata_assign_to_cpu(task_metadata, cpu_id) do { \
    (task_metadata)->dsq_id = GRID_DSQ_ID((cpu_id), GRID_DSQ_IDX((task_metadata)->dsq_id)); \
} while(0)

/**
 * Assigns the task to the local CPU. Updates the task_metadata->dsq_id
 * to include the current local processor ID.
 */
#define task_metadata_assign_to_local_cpu(task_metadata) do { \
    u32 __cpu = bpf_get_smp_processor_id(); \
    task_metadata_assign_to_cpu(task_metadata, __cpu); \
} while(0)

// *========================== Userspace Input ==========================* //

/**
 * Data to be populated by userspace
 */
const volatile u32 nr_cpus; // Number of CPU cores
const volatile u32 target_pid_ns_inum; // Loader's PID namespace inode number
const volatile u32 latency[GRID_NR_ROWS]; // Latency target for each row in grid (us)
const volatile u32 slices[GRID_NR_COLS]; // Time slices for each column in grid (us)
const volatile u32 drr_quanta[GRID_NR_ROWS]; // Quanta for DRR (us)

#if defined(RECORD_EVENT_TASK_ENQUEUE) || defined(RECORD_EVENT_TASK_CANCELLED) || defined(RECORD_EVENT_TASK_PREEMPT) || defined(RECORD_EVENT_TASK_RUNNING) || defined(RECORD_EVENT_TASK_STOPPING)
/*
 * Resolves a task's PID inside the user-space loader's PID namespace
 * (target_pid_ns_inum). Returns 0 for tasks outside that namespace to avoid
 * PID collisions when grid_sched is launched inside a child PID namespace.
 */
static __noinline u32 get_task_ns_pid(struct task_struct *p) {
    if (!p)
        return 0;

    u32 root_pid = BPF_CORE_READ(p, pid);
    if (target_pid_ns_inum == 0)
        return root_pid;

    struct pid *tpid = BPF_CORE_READ(p, thread_pid);
    if (!tpid)
        return 0;

    u32 level = BPF_CORE_READ(tpid, level);
    if (level >= 8)
        level = 7;

    struct upid up = {};
    for (u32 i = 0; i < 8; ++i) {
        if (i > level)
            break;
        if (bpf_core_read(&up, sizeof(up), &tpid->numbers[i]) == 0 && up.ns) {
            u32 inum = BPF_CORE_READ(up.ns, ns.inum);
            if (inum == target_pid_ns_inum && up.nr > 0)
                return (u32)up.nr;
        }
    }

    return 0;
}
#endif

static void debug_printk_config() {
    bpf_debug("nr_cpus = %d", nr_cpus);
    for (u32 i = 0; i < GRID_NR_ROWS; ++i) {
        bpf_debug("latency[%u] = %u us", i, latency[i]);
    }
    for (u32 i = 0; i < GRID_NR_COLS; ++i) {
        bpf_debug("slices[%u] = %u us", i, slices[i]);
    }
    for (u32 i = 0; i < GRID_NR_ROWS; ++i) {
        bpf_debug("drr_quanta[%u] = %u us", i, drr_quanta[i]);
    }
}

#define for_each_cpu(cpu) for (u32 cpu = 0; cpu < nr_cpus; ++cpu)

// *========================== eBPF Maps ==========================* //

// per-Task data used in scheduling
struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, int);
    __type(value, struct task_metadata);
} grid_task_data SEC(".maps");

static inline struct task_metadata *get_task_metadata(struct task_struct *p) {
	return bpf_task_storage_get(&grid_task_data, p, &task_metadata_init, BPF_LOCAL_STORAGE_GET_F_CREATE);
}

/*
 * Per-CPU state: global array so work stealing can read
 * remote CPU states for cross-CPU visibility
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __type(key, u32);
    __type(value, struct cpu_state);
    __uint(max_entries, 1024); /* upper bound on nr_cpus */
} grid_cpu_state SEC(".maps");

static inline struct cpu_state *get_cpu_state_of(u32 cpu) {
    return bpf_map_lookup_elem(&grid_cpu_state, &cpu);
}

static inline struct cpu_state *get_cpu_state() {
    u32 cpu = bpf_get_smp_processor_id();
    return get_cpu_state_of(cpu);
}

/*
 * Per-CPU telemetry: task counts for live user-space polling.
 * Index = cpu_id. Value = total runnable tasks on that CPU.
 */
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __type(key, u32);
    __type(value, u32);
    __uint(max_entries, 1);
} grid_telemetry SEC(".maps");

static inline void telemetry_update_task_count(struct cpu_state *state) {
    u32 key = 0;
    u32 *count = bpf_map_lookup_elem(&grid_telemetry, &key);
    if (count)
        *count = state->total_tasks;
}

// *========================== Syscall Tracepoint Handlers ==========================* //
// Y-Axis Classification: attach to sleep-inducing syscalls to tag tasks

/*
 * Helper: write a sleep classification flag to the task's metadata.
 * Called from tracepoint handlers when a task enters a blocking syscall.
 */
static inline void set_task_sleep_flag(struct task_struct *p, u32 flag) {
    struct task_metadata *meta = get_task_metadata(p);
    if (meta)
        meta->sleep_flag = flag;
}

/*
 * Unified sys_enter handler for Y-axis syscall latency classification.
 * Consolidated into a single program to minimize per-syscall BPF invocation overhead.
 */
SEC("tp_btf/sys_enter")
int BPF_PROG(grid_sys_enter, struct pt_regs *regs, long id) {
    struct task_struct *p;
    u32 flag;

    switch (id) {
    case 202:  /* __NR_futex */
        flag = SLEEP_FLAG_FUTEX;
        break;
    case 0:    /* __NR_read */
    case 17:   /* __NR_pread64 */
    case 19:   /* __NR_readv */
        flag = SLEEP_FLAG_READ;
        break;
    case 1:    /* __NR_write */
    case 18:   /* __NR_pwrite64 */
    case 20:   /* __NR_writev */
        flag = SLEEP_FLAG_WRITE;
        break;
    case 7:    /* __NR_poll */
    case 23:   /* __NR_select */
    case 232:  /* __NR_epoll_wait */
    case 281:  /* __NR_epoll_pwait */
    case 441:  /* __NR_epoll_pwait2 */
    case 270:  /* __NR_pselect6 */
    case 271:  /* __NR_ppoll */
        flag = SLEEP_FLAG_POLL;
        break;
    case 35:   /* __NR_nanosleep */
    case 230:  /* __NR_clock_nanosleep */
        flag = SLEEP_FLAG_SLEEP;
        break;
    default:
        return 0;
    }

    p = (struct task_struct *)bpf_get_current_task_btf();
    set_task_sleep_flag(p, flag);
    return 0;
}

// *========================== SCX Callbacks ==========================* //

s32 BPF_STRUCT_OPS_SLEEPABLE(grid_init) {
    debug_printk_config();

    // Set up initial per-task data for scheduler
	task_metadata_initialize();

    u32 total_dsq_created = 0;
    bpf_debug("Initializing DSQs");
    for_each_cpu(cpu) {
        for_each_cpu_dsq(id, cpu) {
            if (scx_bpf_create_dsq(id, 0) < 0) {
                bpf_printk("Failed to create DSQ #%llu (CPU = %llu, row = %llu, col = %llu)", 
                    id, GRID_DSQ_CPU(id), GRID_DSQ_ROW(id), GRID_DSQ_COL(id));
			    return -1;
            }
            bpf_printk("Created DSQ #%llx", id);
            ++total_dsq_created;
        }
    }

    bpf_printk("CREATED TOTAL OF %u DSQs WITH %u CPUS", total_dsq_created, nr_cpus);
    bpf_debug("Initialized all DSQs successfully");

    report_event(EVENT_SCHED_START);

    return 0;
}


void BPF_STRUCT_OPS(grid_exit, struct scx_exit_info *ei) {
    bpf_debug("Destroying DSQs");
    for_each_cpu(cpu) {
        for_each_cpu_dsq(id, cpu) {
            scx_bpf_destroy_dsq(id);
        }
    }
    bpf_debug("Done destroying all DSQs");

    report_event(EVENT_SCHED_END);

    UEI_RECORD(uei, ei);
}

/**
 * Initializes/updates task_metadata DSQ coordinates, consumes Y-axis sleep_flag
 * on wakeups, and computes the timeslice duration and enqueue timestamp.
 */
static __always_inline dsq_id_t prepare_task_for_cpu(struct task_metadata *task_metadata, u32 cpu, bool is_wakeup) {
    if (!is_task_metadata_initialized(task_metadata)) {
        task_metadata->dsq_id = GRID_DSQ_COORD(DEFAULT_ROW, DEFAULT_COL);
    }

    /*
     * Y-Axis: On wakeup, read the sleep_flag set by syscall tracepoint
     * handlers to compute the target row index.
     */
    if (is_wakeup) {
        u32 flag = task_metadata->sleep_flag;
        u32 new_row = (flag < 8) ? sleep_flag_to_row[flag] : DEFAULT_ROW;
        u32 cur_col = GRID_DSQ_COL(task_metadata->dsq_id);
        task_metadata->dsq_id = GRID_DSQ_COORD(new_row, cur_col);
        task_metadata->sleep_flag = SLEEP_FLAG_NONE;
    }

    /*
     * Extract coordinate cleanly (0..63) to prevent previous CPU ID
     * bits from nesting into the new DSQ ID across migrations.
     */
    u32 coord = GRID_DSQ_IDX(task_metadata->dsq_id);
    dsq_id_t dsq = GRID_DSQ_ID(cpu, coord);
    task_metadata->dsq_id = dsq;

    u32 col = GRID_DSQ_COL(dsq);
    if (col >= GRID_NR_COLS) col = DEFAULT_COL;
    task_metadata->timeslice_duration = (u64)slices[col] * NS_PER_US;
    task_metadata->enqueue_time = bpf_ktime_get_ns();

    return dsq;
}

/**
 * Initial Task Placement & Wakeup CPU Selection (Design §Initial Task Placement):
 * Fast path: probes prev_cpu via scx_bpf_test_and_clear_cpu_idle() for cache locality,
 * falling back to scx_bpf_pick_idle_cpu(). When an idle CPU is claimed, direct-dispatches
 * into SCX_DSQ_LOCAL (skipping grid DSQ insertion and atomic grid counters).
 * Fallback: when all CPUs are busy, scans online CPUs using a pre-read affinity bitmask
 * to select the grid with the fewest runnable tasks, tie-breaking from prev_cpu.
 */
s32 BPF_STRUCT_OPS(grid_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags) {
    u32 total = nr_cpus;
    if (total == 0 || total > 64)
        total = 64;

    const cpumask_t *cpus_ptr = BPF_CORE_READ(p, cpus_ptr);
    unsigned long cpus_mask = cpus_ptr ? BPF_CORE_READ(cpus_ptr, bits[0]) : ~0UL;

    s32 idle_cpu = -1;
    if (prev_cpu >= 0 && (u32)prev_cpu < total &&
        (cpus_mask & (1UL << ((u32)prev_cpu & 63))) &&
        scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
        idle_cpu = prev_cpu;
    } else {
        idle_cpu = scx_bpf_pick_idle_cpu(p->cpus_ptr, 0);
    }

    if (idle_cpu >= 0 && (u32)idle_cpu < nr_cpus) {
        struct task_metadata *task_metadata = get_task_metadata(p);
        if (task_metadata && !task_metadata->on_queue) {
            prepare_task_for_cpu(task_metadata, (u32)idle_cpu, true);
            task_metadata->on_queue = false;
            scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, task_metadata->timeslice_duration, 0);
        }
        return idle_cpu;
    }

    s32 best_cpu = -1;
    u32 min_load = (u32)-1;
    u32 start_cpu = (prev_cpu >= 0) ? (u32)prev_cpu : 0;

    int i;
    bpf_for(i, 0, total) {
        u32 cand_cpu = (start_cpu + (u32)i) % total;

        if (!(cpus_mask & (1UL << (cand_cpu & 63))))
            continue;

        struct cpu_state *state = get_cpu_state_of(cand_cpu);
        if (!state)
            continue;

        /*
         * Atomic reads prevent tearing / data races with concurrent updates.
         * Account for both queued tasks (total_tasks) and whether a task is
         * actively running (active_row_p1 > 0) so empty DSQs on busy CPUs do
         * not falsely tie with truly unoccupied CPUs.
         */
        u32 tasks = READ_ONCE(state->total_tasks);
        u32 active = (READ_ONCE(state->active_row_p1) > 0) ? 1 : 0;
        u32 load = tasks + active;

        if (load == 0) {
            /* Found a truly unoccupied CPU: immediately select it */
            return (s32)cand_cpu;
        }

        if (load < min_load) {
            min_load = load;
            best_cpu = (s32)cand_cpu;
        }
    }

    if (best_cpu >= 0)
        return best_cpu;

    return prev_cpu;
}

/**
 * Triggers when a task is being enqueued. Two possible cases:
 * 
 * (1) The task is new to the scheduler and its per-task data is not
 *     initialized. Set to default row and column positions.
 * (2) The task has been scheduled before — use its computed (i_next, c_next).
 * 
 * On wakeup: also checks if running task should be preempted based on
 * latency target comparison (Design §Wakeup Preemption Trigger).
 */
void BPF_STRUCT_OPS(grid_enqueue, struct task_struct *p, u64 enq_flags) {
    s32 task_cpu = scx_bpf_task_cpu(p);
    u32 cpu = (task_cpu >= 0 && task_cpu < (s32)nr_cpus) ? (u32)task_cpu : bpf_get_smp_processor_id();

    struct task_metadata *task_metadata = get_task_metadata(p);
    if (!task_metadata) {
        // Failed to allocate task metadata!
        scx_bpf_error("Failed to allocate task metadata");
        return;
    }

    /*
     * If the task was already marked on_queue (e.g. re-enqueue via
     * SCX_ENQ_REENQ or migration without an explicit dequeue callback),
     * remove it from its previous CPU/DSQ first to prevent double-counting.
     */
    if (task_metadata->on_queue) {
        u32 prev_cpu = GRID_DSQ_CPU(task_metadata->dsq_id);
        struct cpu_state *prev_state = get_cpu_state_of(prev_cpu);
        if (prev_state) {
            cpu_state_deq_task(prev_state, task_metadata->dsq_id);
            if (prev_cpu == cpu)
                telemetry_update_task_count(prev_state);
        }
        task_metadata->on_queue = false;
    }

    dsq_id_t old_dsq = is_task_metadata_initialized(task_metadata) ? task_metadata->dsq_id : 0;

    dsq_id_t dsq = prepare_task_for_cpu(task_metadata, cpu, (enq_flags & SCX_ENQ_WAKEUP) != 0);

    struct cpu_state *state = get_cpu_state_of(cpu);
    if (!state) return;

    // Set flag that it is on the queue
    task_metadata->on_queue = true;
    
    // Insert into DSQ first
    scx_bpf_dsq_insert(p, 
        dsq, 
        task_metadata->timeslice_duration, 
        0);

    // Update CPU summary information and task counters after insertion
    cpu_state_enq_task(state, dsq);

    u32 wake_row = GRID_DSQ_ROW(task_metadata->dsq_id);
#if defined(RECORD_EVENT_TASK_ENQUEUE) || defined(RECORD_EVENT_TASK_PREEMPT)
    u32 task_pid = get_task_ns_pid(p);
#endif

    // If enqueued to a remote CPU:
    if (cpu != bpf_get_smp_processor_id()) {
        /*
         * Remote Wakeup Preemption:
         * Preempt the remote CPU only if it is actively executing a task from
         * a strictly less-urgent row (wake_row < remote_curr_row). Equal-priority
         * peers and idle CPUs receive a normal kick to avoid preemption thrashing.
         */
        u32 remote_active = READ_ONCE(state->active_row_p1);
        if ((enq_flags & SCX_ENQ_WAKEUP) && remote_active > 0 && wake_row < (remote_active - 1)) {
            scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT);
            report_event(EVENT_TASK_PREEMPT,
                .pid = task_pid,
                .dsq = task_metadata->dsq_id,
                .victim_pid = 0);
        } else {
            scx_bpf_kick_cpu(cpu, 0);
        }
    }

    bpf_debug("CPU #%u enqueued task %d (%s) on DSQ ID %llx", cpu, p->pid, p->comm, task_metadata->dsq_id);
    bpf_debug("Set summary flag to %llx", state->summary);

    // Report enqueue event to ring buffer
    report_event(EVENT_TASK_ENQUEUE,
        .pid = task_pid,
        .old = old_dsq,
        .new = task_metadata->dsq_id);

    /*
     * Wakeup Preemption Trigger (Design §Task Lifecycle & Preemption Rules):
     * Preempt only if waking task has strictly higher latency urgency (wake_row < curr_row),
     * running task has met the minimum execution floor (elapsed >= MIN_PREEMPT_EXEC_NS),
     * and remaining slice exceeds waking latency target (T_rem > l_wake).
     */
    if ((enq_flags & SCX_ENQ_WAKEUP) && cpu == bpf_get_smp_processor_id()) {
        if (wake_row < GRID_NR_ROWS) {
            u64 l_wake = (u64)latency[wake_row] * NS_PER_US;
            bool should_preempt = false;
            u32 victim_pid = 0;

            struct task_struct *curr = (struct task_struct *)bpf_get_current_task_btf();
            if (curr && curr != p) {
                struct task_metadata *curr_meta = get_task_metadata(curr);
                if (curr_meta && curr_meta->timeslice_start > 0) {
                    u32 curr_row = GRID_DSQ_ROW(curr_meta->dsq_id);
                    if (wake_row < curr_row) {
                        u64 now = bpf_ktime_get_ns();
                        u64 elapsed = (now > curr_meta->timeslice_start) ?
                                      (now - curr_meta->timeslice_start) : 0;
                        u64 t_rem = (curr_meta->timeslice_duration > elapsed) ?
                                    (curr_meta->timeslice_duration - elapsed) : 0;
                        if (elapsed >= MIN_PREEMPT_EXEC_NS && t_rem > l_wake) {
                            should_preempt = true;
#ifdef RECORD_EVENT_TASK_PREEMPT
                            victim_pid = get_task_ns_pid(curr);
#else
                            victim_pid = curr->pid;
#endif
                        }
                    }
                }
            }

            if (should_preempt) {
                /* Request preemption on this CPU */
                scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT);
                bpf_debug("Wakeup preemption: wake_row=%u latency=%llu preempting pid=%u",
                          wake_row, l_wake, victim_pid);

                // Report preemption event
                report_event(EVENT_TASK_PREEMPT,
                    .pid = task_pid,
                    .dsq = task_metadata->dsq_id,
                    .victim_pid = victim_pid);
            }
        }
    }

    // Update telemetry
    telemetry_update_task_count(state);
}

void BPF_STRUCT_OPS(grid_dequeue, struct task_struct *p, u64 deq_flags) {
    // To capture spurious parameter change or process being terminated
    // DOES NOT CALL WHEN A TASK IS MOVED FROM A USER DSQ TO A TERMINAL DSQ

    struct task_metadata *task_metadata = get_task_metadata(p);

	// If task is not initialized, then do nothing. Should not happen!
	if (!task_metadata || !is_task_metadata_initialized(task_metadata)) {
		return;
	}

	// If task is not on the queue, then do nothing
	if (!task_metadata->on_queue) {
		return;
	}

    // Mark task is not being on a queue anymore
    task_metadata->on_queue = false;

    // Reset fields of the task metadata
    task_metadata->enqueue_time = 0;
    task_metadata->timeslice_start = 0;
    task_metadata->timeslice_duration = 0;

    // Update the CPU state WHERE THE TASK WAS ACTUALLY ENQUEUED
    u32 target_cpu = GRID_DSQ_CPU(task_metadata->dsq_id);
    struct cpu_state *state = get_cpu_state_of(target_cpu);
    if (!state) return;
    cpu_state_deq_task(state, task_metadata->dsq_id);

    // Report cancelled event (task removed from DSQ before dispatch)
#ifdef RECORD_EVENT_TASK_CANCELLED
    report_event(EVENT_TASK_CANCELLED,
        .pid = get_task_ns_pid(p),
        .dsq = task_metadata->dsq_id);
#endif

    // Update telemetry
    if (target_cpu == bpf_get_smp_processor_id()) {
        telemetry_update_task_count(state);
    }
}

// *========================== DRR Dispatch ==========================* //

#define drr_can_schedule(cpu_state, row, cost) (cpu_state_row_metadata((cpu_state), (row)).deficit >= (s32)(cost))

#define DRR_MAX_DEFICIT(row) (drr_quanta[(row)] + slices[GRID_NR_COLS - 1])

#define drr_apply_quantum(cpu_state, row, quantum) do { \
	(cpu_state)->rows[(row)].deficit += (s32)(quantum); \
	if ((cpu_state)->rows[(row)].deficit > (s32)DRR_MAX_DEFICIT(row)) \
		(cpu_state)->rows[(row)].deficit = (s32)DRR_MAX_DEFICIT(row); \
} while (0)

#define drr_apply_cost(cpu_state, row, cost) do { \
    (cpu_state)->rows[(row)].deficit -= (s32)(cost); \
} while (0)

/*
 * Work Stealing helper (Design §Multi-Core Load Balancing):
 * If local grid is completely empty, steal a task from a remote CPU.
 * Marked __noinline so the BPF verifier verifies it in an isolated frame,
 * preventing state space explosion in grid_dispatch.
 */
static __noinline bool try_work_steal(s32 cpu, struct cpu_state *state) {
    u32 total = nr_cpus;
    if (total == 0)
        return false;
    if (total > 64)
        total = 64;

    s32 target_cpu = -1;
    struct cpu_state *target_remote = NULL;
    u32 target_row = (u32)-1;
    u32 target_col = (u32)-1;

    int i;
    bpf_for(i, 0, total) {
        u32 remote_cpu = ((u32)cpu + 1 + (u32)i) % total;
        if (remote_cpu == (u32)cpu)
            continue;

        struct cpu_state *remote = get_cpu_state_of(remote_cpu);
        if (!remote)
            continue;

        u32 remote_tasks = READ_ONCE(remote->total_tasks);
        if (remote_tasks == 0)
            continue;

        /*
         * Work conservation: steal if remote has >= WORK_STEAL_MIN_TASKS queued,
         * or has 1 queued task while already actively executing another task.
         */
        if (remote_tasks < WORK_STEAL_MIN_TASKS && READ_ONCE(remote->active_row_p1) == 0)
            continue;

        grid_summary_t remote_sum = READ_ONCE(remote->summary);
        if (!remote_sum)
            continue;

        target_row = (u32)-1;
        target_col = (u32)-1;

        /* Find lowest-urgency non-empty row first (Row 7, 6, ..., 0) */
        int ri;
        bpf_for(ri, 0, GRID_NR_ROWS) {
            u32 r = (GRID_NR_ROWS - 1) - (u32)ri;
            if (r >= GRID_NR_ROWS)
                continue;
            if (remote_sum & grid_row_masks[r]) {
                target_row = r;
                break;
            }
        }
        if (target_row >= GRID_NR_ROWS)
            continue;

        /* Find rightmost (longest-slice) non-empty column in target_row without reading remote->rows */
        int ci;
        bpf_for(ci, 0, GRID_NR_COLS) {
            u32 c = (GRID_NR_COLS - 1) - (u32)ci;
            if (c >= GRID_NR_COLS)
                continue;
            if (remote_sum & SUMMARY_ROW_COL(target_row, c)) {
                target_col = c;
                break;
            }
        }
        if (target_col < GRID_NR_COLS) {
            target_cpu = (s32)remote_cpu;
            target_remote = remote;
            break;
        }
    }

    if (target_cpu < 0 || !target_remote || target_row >= GRID_NR_ROWS || target_col >= GRID_NR_COLS)
        return false;

    /* Exactly ONE scx_bpf_dsq_move_to_local call in try_work_steal */
    dsq_id_t remote_dsq = GRID_DSQ_ID((u32)target_cpu, GRID_DSQ_COORD(target_row, target_col));
    if (scx_bpf_dsq_move_to_local(remote_dsq)) {
        bpf_debug("CPU #%d stole task from CPU #%d DSQ (%u,%u)",
                  cpu, target_cpu, target_row, target_col);
        cpu_state_deq_task(target_remote, remote_dsq);

        telemetry_update_task_count(state);

        report_event(EVENT_TASK_MIGRATE,
            .pid = 0,
            .src_cpu = (u32)target_cpu,
            .dst_cpu = cpu,
            .dsq = remote_dsq);

        report_event(EVENT_TASK_DISPATCH,
            .pid = 0,
            .dsq = remote_dsq);
        return true;
    }

    return false;
}

/*
 * Helper for local dispatch: finds the next schedulable column in a non-empty row
 * starting from next_col_sched whose slice cost fits within row's DRR deficit.
 * Must only be called on the local CPU inside grid_dispatch().
 */
static __always_inline s32 find_schedulable_col(struct cpu_state *state, u32 row) {
    u32 start_col = cpu_state_row_metadata(state, row).next_col_sched;
    if (start_col >= GRID_NR_COLS)
        start_col = 0;

    int ci;
    bpf_for(ci, 0, GRID_NR_COLS) {
        u32 col = (start_col + (u32)ci) % GRID_NR_COLS;
        if (col >= GRID_NR_COLS)
            continue;
        if (!(state->summary & SUMMARY_ROW_COL(row, col)))
            continue;
        if (drr_can_schedule(state, row, slices[col]))
            return (s32)col;
    }

    return -1;
}

/*
 * Helper for local dispatch: selects the next non-empty (row, col) cell using
 * bounded priority streak (Rows 0..DEFAULT_ROW-1) followed by Deficit Round Robin.
 * Marked __noinline so the BPF verifier verifies it in an isolated frame.
 * Returns packed (is_prio << 6) | (row << 3) | col, or -1 if no cell is ready.
 */
static __noinline s32 select_next_grid_cell(struct cpu_state *state) {
    if (!state)
        return -1;

    grid_summary_t summary = READ_ONCE(state->summary);

    /*
     * Bounded Priority Streak for Latency-Critical Rows (Rows 0..DEFAULT_ROW-1):
     * Dispatch interactive rows ahead of DRR up to MAX_PRIO_STREAK consecutive
     * turns so wakeup preemptions take effect immediately while guaranteeing a
     * fair DRR pass whenever the streak limit is reached.
     */
    if (state->prio_streak < MAX_PRIO_STREAK &&
        (summary & (grid_row_masks[0] | grid_row_masks[1] | grid_row_masks[2]))) {
        int prio_row;
        bpf_for(prio_row, 0, DEFAULT_ROW) {
            u32 pr = (u32)prio_row;
            if (pr >= GRID_NR_ROWS)
                break;

            if (!(summary & grid_row_masks[pr])) {
                cpu_state_row_metadata(state, pr).deficit = 0;
                continue;
            }

            s32 col = find_schedulable_col(state, pr);
            if (col < 0) {
                drr_apply_quantum(state, pr, drr_quanta[pr]);
                col = find_schedulable_col(state, pr);
            }
            if (col >= 0 && (u32)col < GRID_NR_COLS) {
                return (s32)((1U << 6) | ((pr & 7U) << 3) | ((u32)col & 7U));
            }
        }
    }

    /*
     * Fair DRR dispatch across all rows (0..7), starting from next_row_sched.
     * Runs when priority streak is exhausted or no latency-critical row was chosen.
     */
    u32 start_row = state->next_row_sched;
    if (start_row >= GRID_NR_ROWS)
        start_row = 0;

    int iter;
    bpf_for(iter, 0, DRR_MAX_ITERATIONS) {
        int ri;
        bpf_for(ri, 0, GRID_NR_ROWS) {
            u32 row = (start_row + (u32)ri) % GRID_NR_ROWS;
            if (row >= GRID_NR_ROWS)
                continue;

            if (!(summary & grid_row_masks[row])) {
                cpu_state_row_metadata(state, row).deficit = 0;
                continue;
            }

            drr_apply_quantum(state, row, drr_quanta[row]);

            s32 col = find_schedulable_col(state, row);
            if (col >= 0 && (u32)col < GRID_NR_COLS) {
                return (s32)(((row & 7U) << 3) | ((u32)col & 7U));
            }
        }
    }

    return -1;
}

/*
 * grid_dispatch: Select a task to run using the two-tier fairness engine.
 *   - Bounded Priority Streak for latency-critical rows (Rows 0..DEFAULT_ROW-1)
 *     up to MAX_PRIO_STREAK consecutive dispatches
 *   - Inter-row Deficit Round Robin across all rows (weighted by drr_quanta[])
 *   - Intra-row Standard Round Robin across columns
 *
 * If the local grid is empty, reset prio_streak and attempt work stealing.
 * If a selected DSQ is unexpectedly empty (e.g. concurrent work steal or stale
 * bitmap bit), heal the bitmap if its counter is 0 and retry another DSQ.
 */
void BPF_STRUCT_OPS(grid_dispatch, s32 cpu, struct task_struct *prev) {
    struct cpu_state *state = get_cpu_state();
    if (!state) return;

    int attempt;
    bpf_for(attempt, 0, 4) {
        /*
         * Work Stealing (Design §Multi-Core Load Balancing):
         * If local grid is completely empty, steal from remote CPUs.
         */
        if (!READ_ONCE(state->summary)) {
            state->prio_streak = 0;
            try_work_steal(cpu, state);
            return;
        }

        bpf_debug("CPU #%d Summary %llx", cpu, state->summary);

        s32 pick = select_next_grid_cell(state);
        if (pick < 0)
            break;

        bool is_prio_fastpath = (((u32)pick >> 6) & 1U) != 0;
        u32 target_row = ((u32)pick >> 3) & 7U;
        u32 target_col = (u32)pick & 7U;

        if (target_row >= GRID_NR_ROWS || target_col >= GRID_NR_COLS)
            break;

        u32 coord = GRID_DSQ_COORD(target_row, target_col);
        dsq_id_t dsq = GRID_DSQ_ID(cpu, coord);
        if (scx_bpf_dsq_move_to_local(dsq)) {
            drr_apply_cost(state, target_row, slices[target_col]);
            if (is_prio_fastpath) {
                state->prio_streak += 1;
            } else {
                state->prio_streak = 0;
                state->next_row_sched = (target_row + 1) % GRID_NR_ROWS;
            }
            cpu_state_deq_task(state, dsq);
            if (!(READ_ONCE(state->summary) & grid_row_masks[target_row])) {
                cpu_state_row_metadata(state, target_row).deficit = 0;
            }
            cpu_state_row_metadata(state, target_row).next_col_sched = (target_col + 1) % GRID_NR_COLS;

            report_event(EVENT_TASK_DISPATCH,
                .pid = 0,
                .dsq = dsq);

            telemetry_update_task_count(state);
            return;
        }

        /*
         * Selected DSQ was empty: clear stale summary bit if counter is 0,
         * advance cursors (yielding priority streak to DRR), and retry.
         */
        if (coord < GRID_SIZE && READ_ONCE(state->task_counters[coord]) == 0) {
            grid_summary_t mask = DSQ_TO_SUMMARY(dsq);
            __sync_fetch_and_and(&state->summary, ~mask);
            if (READ_ONCE(state->task_counters[coord]) > 0) {
                __sync_fetch_and_or(&state->summary, mask);
            }
        }
        cpu_state_row_metadata(state, target_row).next_col_sched = (target_col + 1) % GRID_NR_COLS;
        if (is_prio_fastpath) {
            state->prio_streak = MAX_PRIO_STREAK;
        } else {
            state->prio_streak = 0;
            state->next_row_sched = (target_row + 1) % GRID_NR_ROWS;
        }
    }

    /*
     * If all attempts finished without scheduling a task, advance
     * the row pointer and reset prio_streak to guarantee forward progress.
     */
    state->prio_streak = 0;
    state->next_row_sched = (state->next_row_sched + 1) % GRID_NR_ROWS;
}

/*
 * grid_running: Called when a task begins executing on a CPU.
 * Records the timeslice start time for X-axis feedback computation.
 */
void BPF_STRUCT_OPS(grid_running, struct task_struct *p) {
    bpf_debug("Running is called");
    u32 cpu = bpf_get_smp_processor_id();
    
    struct task_metadata *task_metadata = get_task_metadata(p);
    struct cpu_state *state = get_cpu_state();

    if (!task_metadata) {
        bpf_debug("Task without initialized metadata issued running callback");
        return;
    }

    if (!is_task_metadata_initialized(task_metadata)) {
		task_metadata->dsq_id = GRID_DSQ_ID(cpu, GRID_DSQ_COORD(DEFAULT_ROW, DEFAULT_COL));
	}

    // Set the start time of the timeslice
    task_metadata->timeslice_start = bpf_ktime_get_ns();
    task_metadata->on_queue = false;
    task_metadata_assign_to_local_cpu(task_metadata);

    if (state) {
        WRITE_ONCE(state->active_row_p1, GRID_DSQ_ROW(task_metadata->dsq_id) + 1);
    }

#ifdef RECORD_EVENT_TASK_RUNNING
    report_event(EVENT_TASK_RUNNING,
        .pid = get_task_ns_pid(p),
        .dsq = task_metadata->dsq_id);
#endif

    bpf_debug("Running @ CPU #%d Summary %llx", bpf_get_smp_processor_id(), state ? state->summary : 0);
    bpf_debug("Running States: DSQ = %llx | Total Tasks - %u",
        task_metadata->dsq_id, state ? state->total_tasks : 0
    );

}

/*
 * grid_stopping: Called when a task stops running (deschedule event).
 *
 * Implements the X-Axis Time Slice Feedback policy (Design §Core Scheduling):
 *   - T >= t_c         → demotion:  c_next = min(c+1, 7)
 *   - T < t_c / 2      → promotion: c_next = max(c-1, 0)
 *   - t_c/2 <= T < t_c → retention: c_next = c
 *
 * Row (Y-axis) is set here to default; it will be overridden on wakeup
 * by the syscall tracepoint classification.
 */
void BPF_STRUCT_OPS(grid_stopping, struct task_struct *p, bool runnable) {
    struct cpu_state *state = get_cpu_state();
    if (state) {
        WRITE_ONCE(state->active_row_p1, 0);
    }

    struct task_metadata *task_metadata = get_task_metadata(p);
	if (!task_metadata) {
        bpf_debug("Task without initialized metadata issued stopping callback");
        return;
    }

    if (!is_task_metadata_initialized(task_metadata)) {
		task_metadata->dsq_id = GRID_DSQ_COORD(DEFAULT_ROW, DEFAULT_COL);
        return;
	}

    dsq_id_t old_dsq = task_metadata->dsq_id;
    u32 old_col = GRID_DSQ_COL(old_dsq);
    u32 old_row = GRID_DSQ_ROW(old_dsq);

    u32 new_col = old_col;

    /*
     * X-Axis Feedback: Measure actual execution time T and compare
     * against the assigned time slice t_c.
     */
    u64 now = bpf_ktime_get_ns();
    u64 T = 0;
    if (task_metadata->timeslice_start > 0 && now > task_metadata->timeslice_start)
        T = now - task_metadata->timeslice_start;

    u64 t_c = task_metadata->timeslice_duration;

    if (t_c > 0) {
        if (T >= t_c) {
            /* Demotion: task consumed full quantum (CPU-bound) */
            new_col = INC_COL(old_col);
        } else if (!runnable && T < t_c / 2) {
            /* Promotion: task voluntarily yielded early (interactive/I/O-bound) */
            new_col = DEC_COL(old_col);
        } else {
            /* Retention: task preempted early or consumed between [t_c/2, t_c) */
            new_col = old_col;
        }
    }

    /*
     * Preserve Y-axis row orthogonally: whether sleeping or runnable,
     * keep old_row intact (sleepers will re-classify on wakeup via tracepoint).
     */
    u32 cpu = bpf_get_smp_processor_id();
    task_metadata->dsq_id = GRID_DSQ_ID(cpu, GRID_DSQ_COORD(old_row, new_col));

#if defined(RECORD_EVENT_TASK_STOPPING) || defined(RECORD_EVENT_TASK_PREEMPT)
    u32 task_pid = get_task_ns_pid(p);
#endif

#ifdef RECORD_EVENT_TASK_STOPPING
    report_event(EVENT_TASK_STOPPING,
        .pid = task_pid,
        .runnable = runnable ? 1 : 0,
        .dsq = old_dsq);
#endif

    if (runnable) {
        // Task stopped while still runnable (preempted / time slice expired)
#ifdef RECORD_EVENT_TASK_PREEMPT
        report_event(EVENT_TASK_PREEMPT,
            .pid = task_pid,
            .dsq = old_dsq,
            .victim_pid = task_pid);
#endif
    }

    bpf_debug("Stopping: pid=%d T=%llu t_c=%llu old_col=%u new_col=%u",
              p->pid, T, t_c, old_col, new_col);
}


SCX_OPS_DEFINE(grid_ops,
	       .select_cpu	= (void*) grid_select_cpu,
	       .init 		= (void*) grid_init,
	       .exit 		= (void*) grid_exit,
		   .enqueue 	= (void*) grid_enqueue,
		   .dequeue 	= (void*) grid_dequeue,
		   .dispatch 	= (void*) grid_dispatch,
		   .running 	= (void*) grid_running,
		   .stopping 	= (void*) grid_stopping,
	       .name = "grid");
