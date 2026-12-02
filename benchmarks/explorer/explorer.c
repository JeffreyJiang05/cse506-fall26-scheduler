#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <linux/futex.h>

#define GRID_NR_ROWS 8
#define GRID_NR_COLS 8
#define DEFAULT_ROW 3
#define DEFAULT_COL 3

/* Direct syscall numbers matching src/bpf/grid.bpf.c tracepoints */
static inline int sys_futex_wait(volatile uint32_t *uaddr, uint32_t val)
{
    return (int)syscall(SYS_futex, uaddr, FUTEX_WAIT_PRIVATE, val, NULL, NULL, 0);
}

static inline int sys_futex_wake(volatile uint32_t *uaddr, int val)
{
    return (int)syscall(SYS_futex, uaddr, FUTEX_WAKE_PRIVATE, val, NULL, NULL, 0);
}

static inline pid_t get_tid(void)
{
    return (pid_t)syscall(SYS_gettid);
}

static inline uint64_t get_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t get_thread_nivcsw(void)
{
    struct rusage ru;
    if (getrusage(RUSAGE_THREAD, &ru) == 0)
        return (uint64_t)ru.ru_nivcsw;
    return 0;
}

enum wake_op_type {
    WAKE_NONE  = 0,
    WAKE_FUTEX = 1,
    WAKE_READ  = 2,
    WAKE_WRITE = 3,
};

typedef struct {
    /* Configuration */
    int target_cpu;
    bool use_buddy;
    int loops;
    uint32_t dwell_ms;
    bool quiet;
    bool verbose;
    uint32_t slices_us[GRID_NR_COLS];

    /* Runtime tracking */
    uint32_t cur_row;
    uint32_t cur_col;
    uint32_t visit_counts[GRID_NR_ROWS][GRID_NR_COLS];
    uint64_t total_transitions;
    volatile uint64_t compute_sink;

    /* Synchronization for blocking syscalls (futex, read, write) */
    atomic_bool stop_flag;
    atomic_uint_fast64_t wake_seq;
    atomic_uint_fast64_t wake_ack;
    atomic_int wake_op;
    atomic_uint_fast32_t wake_hold_ms;
    volatile uint32_t futex_word;

    /* Pipes: poll_pipe (stays empty), read_pipe (waker writes), write_pipe (stays full) */
    int poll_pipe[2];
    int read_pipe[2];
    int write_pipe[2];
} explorer_ctx_t;

static void print_usage(const char *prog_name)
{
    fprintf(stderr, "Usage: %s [options]\n", prog_name);
    fprintf(stderr, "\nLive demo benchmark showing dynamic 2D movement across the scx_grid matrix.\n");
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -c <cpu>       Pin explorer & contention buddy to CPU (default: 0, -1 = unpinned)\n");
    fprintf(stderr, "  -d <ms>        Dwell time per showcased cell in ms (default: 750)\n");
    fprintf(stderr, "  -q <list>      Colon-separated slice durations in us for Col 0..7\n");
    fprintf(stderr, "                 (default: 1000:2000:4000:8000:16000:32000:64000:128000)\n");
    fprintf(stderr, "  -i <loops>     Number of demo tour passes (default: 1)\n");
    fprintf(stderr, "  -B             Disable co-scheduled CPU contention buddy thread\n");
    fprintf(stderr, "  -v             Verbose: print every repeat dwell cycle too\n");
    fprintf(stderr, "  -Q             Quiet: suppress live step output, print summary only\n");
    fprintf(stderr, "  -h             Display this help message and exit\n");
}

static int parse_slices_arg(const char *arg, uint32_t out[GRID_NR_COLS])
{
    char *copy = strdup(arg);
    if (!copy)
        return -1;

    char *iter = copy;
    char *tok = NULL;
    int idx = 0;

    while (idx < GRID_NR_COLS && (tok = strsep(&iter, ":,")) != NULL) {
        char *end = NULL;
        errno = 0;
        unsigned long val = strtoul(tok, &end, 10);
        if (errno != 0 || end == tok || *end != '\0' || val == 0 || val > UINT32_MAX) {
            free(copy);
            return -1;
        }
        out[idx++] = (uint32_t)val;
    }

    int extra = (tok != NULL && strsep(&iter, ":,") != NULL);
    free(copy);
    return (idx == GRID_NR_COLS && !extra) ? 0 : -1;
}

static void pin_current_thread(int cpu, const char *role)
{
    if (cpu < 0)
        return;

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);
    if (pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset) != 0) {
        fprintf(stderr, "Warning: failed to pin %s thread to CPU %d: %s\n",
                role, cpu, strerror(errno));
    }
}

static int set_fd_nonblock(int fd, bool nonblock)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (nonblock)
        flags |= O_NONBLOCK;
    else
        flags &= ~O_NONBLOCK;
    return fcntl(fd, F_SETFL, flags);
}

/**
 * Helper thread 1: Wakes the explorer from blocking futex / read / write syscalls.
 * Pinned to a neighboring CPU (when available) so it does not contend on target_cpu.
 */
static void *waker_thread_func(void *arg)
{
    explorer_ctx_t *ctx = (explorer_ctx_t *)arg;
    int nr_cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (ctx->target_cpu >= 0 && nr_cpus > 1) {
        int waker_cpu = (ctx->target_cpu + 1) % nr_cpus;
        pin_current_thread(waker_cpu, "waker");
    }

    uint8_t byte = 1;
    uint8_t drain[4096];
    uint64_t last_seq = 0;
    struct timespec poll_sleep = { .tv_sec = 0, .tv_nsec = 200000 }; /* 200 us */

    while (!atomic_load_explicit(&ctx->stop_flag, memory_order_acquire)) {
        uint64_t cur_seq = atomic_load_explicit(&ctx->wake_seq, memory_order_acquire);
        if (cur_seq == last_seq) {
            nanosleep(&poll_sleep, NULL);
            continue;
        }

        uint32_t hold_ms = atomic_load_explicit(&ctx->wake_hold_ms, memory_order_acquire);
        if (hold_ms < 2)
            hold_ms = 2;

        struct timespec hold_ts = {
            .tv_sec = hold_ms / 1000,
            .tv_nsec = (long)(hold_ms % 1000) * 1000000L
        };
        nanosleep(&hold_ts, NULL);

        int op = atomic_load_explicit(&ctx->wake_op, memory_order_acquire);
        switch (op) {
        case WAKE_FUTEX:
            ctx->futex_word = 1;
            sys_futex_wake(&ctx->futex_word, 1);
            break;
        case WAKE_READ:
            if (write(ctx->read_pipe[1], &byte, 1) < 0 && errno != EAGAIN) {
                /* ignore during teardown */
            }
            break;
        case WAKE_WRITE:
            if (read(ctx->write_pipe[0], drain, sizeof(drain)) < 0 && errno != EAGAIN) {
                /* ignore during teardown */
            }
            break;
        default:
            break;
        }

        last_seq = cur_seq;
        atomic_store_explicit(&ctx->wake_ack, cur_seq, memory_order_release);
    }

    return NULL;
}

/**
 * Helper thread 2: Co-scheduled CPU contention buddy pinned to target_cpu.
 * Never sleeps voluntarily, so it sinks to (Row 7, Col 7) and ensures
 * timeslice expiration in the explorer produces a runnable context switch.
 */
static void *buddy_thread_func(void *arg)
{
    explorer_ctx_t *ctx = (explorer_ctx_t *)arg;
    pin_current_thread(ctx->target_cpu, "buddy");

    volatile uint64_t acc = 0x9e3779b97f4a7c15ULL;
    while (!atomic_load_explicit(&ctx->stop_flag, memory_order_relaxed)) {
        for (int i = 0; i < 4096; i++) {
            acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL;
        }
    }
    ctx->compute_sink ^= acc;
    return NULL;
}

static void record_visit(explorer_ctx_t *ctx, uint32_t row, uint32_t col,
                         const char *action, bool log_step)
{
    uint32_t prev_r = ctx->cur_row;
    uint32_t prev_c = ctx->cur_col;

    if (row >= GRID_NR_ROWS) row = GRID_NR_ROWS - 1;
    if (col >= GRID_NR_COLS) col = GRID_NR_COLS - 1;

    ctx->cur_row = row;
    ctx->cur_col = col;
    ctx->visit_counts[row][col]++;
    ctx->total_transitions++;

    if (!ctx->quiet && (log_step || ctx->verbose)) {
        printf("  -> (%u,%u) %-18s  [slice=%6u us]  (from (%u,%u))\n",
               row, col, action, ctx->slices_us[col], prev_r, prev_c);
        fflush(stdout);
    }
}

static void refill_write_pipe(explorer_ctx_t *ctx)
{
    uint8_t zero[4096];
    memset(zero, 0, sizeof(zero));
    set_fd_nonblock(ctx->write_pipe[1], true);
    while (write(ctx->write_pipe[1], zero, sizeof(zero)) > 0) {
        /* fill pipe buffer */
    }
    while (write(ctx->write_pipe[1], zero, 1) > 0) {
        /* fill remaining bytes */
    }
    set_fd_nonblock(ctx->write_pipe[1], false);
}

static void drain_read_pipe(explorer_ctx_t *ctx)
{
    uint8_t drain[256];
    set_fd_nonblock(ctx->read_pipe[0], true);
    while (read(ctx->read_pipe[0], drain, sizeof(drain)) > 0) {
        /* drain stale bytes */
    }
    set_fd_nonblock(ctx->read_pipe[0], false);
}

static void wait_waker_ack(explorer_ctx_t *ctx, uint64_t expected_seq)
{
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000 }; /* 50 us */
    while (atomic_load_explicit(&ctx->wake_ack, memory_order_acquire) < expected_seq) {
        nanosleep(&ts, NULL);
    }
}

/**
 * Blocks via the tracepoint-classified syscall mapped to target_row (0, 1, 2, 3, or 5)
 * for approximately sleep_ms milliseconds.
 */
static void perform_blocking_syscall(explorer_ctx_t *ctx, uint32_t target_row, uint32_t sleep_ms)
{
    uint8_t b = 0;
    if (sleep_ms < 2)
        sleep_ms = 2;

    atomic_store_explicit(&ctx->wake_hold_ms, sleep_ms, memory_order_release);

    switch (target_row) {
    case 0: { /* SLEEP_FLAG_FUTEX -> Row 0 */
        for (int retry = 0; retry < 5; retry++) {
            ctx->futex_word = 0;
            atomic_store_explicit(&ctx->wake_op, WAKE_FUTEX, memory_order_release);
            uint64_t seq = atomic_fetch_add_explicit(&ctx->wake_seq, 1, memory_order_acq_rel) + 1;

            int rc = sys_futex_wait(&ctx->futex_word, 0);
            int saved_err = errno;
            wait_waker_ack(ctx, seq);

            if (rc == 0 || saved_err != EAGAIN)
                break;
        }
        break;
    }
    case 1: { /* SLEEP_FLAG_POLL -> Row 1 */
        struct pollfd pfd = { .fd = ctx->poll_pipe[0], .events = POLLIN, .revents = 0 };
        syscall(SYS_poll, &pfd, 1, (int)sleep_ms);
        break;
    }
    case 2: { /* SLEEP_FLAG_READ -> Row 2 */
        drain_read_pipe(ctx);
        for (int retry = 0; retry < 3; retry++) {
            atomic_store_explicit(&ctx->wake_op, WAKE_READ, memory_order_release);
            uint64_t seq = atomic_fetch_add_explicit(&ctx->wake_seq, 1, memory_order_acq_rel) + 1;

            uint64_t t0 = get_monotonic_ns();
            ssize_t n = syscall(SYS_read, ctx->read_pipe[0], &b, 1);
            uint64_t t1 = get_monotonic_ns();
            wait_waker_ack(ctx, seq);

            if (n == 1 && (t1 - t0) >= 100000ULL)
                break;
        }
        break;
    }
    case 3: { /* SLEEP_FLAG_WRITE -> Row 3 */
        refill_write_pipe(ctx);
        for (int retry = 0; retry < 3; retry++) {
            atomic_store_explicit(&ctx->wake_op, WAKE_WRITE, memory_order_release);
            uint64_t seq = atomic_fetch_add_explicit(&ctx->wake_seq, 1, memory_order_acq_rel) + 1;

            uint64_t t0 = get_monotonic_ns();
            ssize_t n = syscall(SYS_write, ctx->write_pipe[1], &b, 1);
            uint64_t t1 = get_monotonic_ns();
            wait_waker_ack(ctx, seq);

            if (n == 1 && (t1 - t0) >= 100000ULL)
                break;
            refill_write_pipe(ctx);
        }
        break;
    }
    case 5: { /* SLEEP_FLAG_SLEEP -> Row 5 */
        struct timespec req = {
            .tv_sec = sleep_ms / 1000,
            .tv_nsec = (long)(sleep_ms % 1000) * 1000000L
        };
        syscall(SYS_nanosleep, &req, NULL);
        break;
    }
    default:
        break;
    }
}

static const char *row_syscall_name(uint32_t row)
{
    switch (row) {
    case 0: return "futex";
    case 1: return "poll";
    case 2: return "read";
    case 3: return "write";
    case 5: return "nanosleep";
    default: return "sleep";
    }
}

static void burn_retention_window(explorer_ctx_t *ctx, uint32_t col)
{
    uint64_t slice_ns = (uint64_t)ctx->slices_us[col] * 1000ULL;
    uint64_t target_burn_ns = (slice_ns * 3ULL) / 4ULL; /* 75% of t_c */

    uint64_t slice_start_ns = get_monotonic_ns();
    uint64_t prev_nivcsw = get_thread_nivcsw();
    volatile uint64_t acc = ctx->compute_sink;
    int preemption_resets = 0;

    while (1) {
        for (int i = 0; i < 512; i++) {
            acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL;
        }
        uint64_t now_ns = get_monotonic_ns();
        uint64_t cur_nivcsw = get_thread_nivcsw();

        if (cur_nivcsw != prev_nivcsw) {
            prev_nivcsw = cur_nivcsw;
            slice_start_ns = now_ns;
            if (++preemption_resets >= 4)
                break;
            continue;
        }

        if ((now_ns - slice_start_ns) >= target_burn_ns)
            break;
    }
    ctx->compute_sink = acc;
}

/**
 * Quick early yield (T < t_c / 2):
 * Moves column left: new_col = max(cur_col - 1, 0), and jumps to target_row.
 */
static void move_left_to_row(explorer_ctx_t *ctx, uint32_t target_row)
{
    perform_blocking_syscall(ctx, target_row, 2);
    uint32_t next_col = (ctx->cur_col > 0) ? (ctx->cur_col - 1) : 0;
    char label[32];
    snprintf(label, sizeof(label), "[yield:%s]", row_syscall_name(target_row));
    record_visit(ctx, target_row, next_col, label, true);
}

/**
 * Retention vertical move (t_c / 2 <= T < t_c):
 * Burns 75% of current slice and blocks via target_row to keep column fixed.
 */
static void move_vertical_to_row(explorer_ctx_t *ctx, uint32_t target_row)
{
    if (ctx->cur_col == 0) {
        move_left_to_row(ctx, target_row);
        return;
    }

    burn_retention_window(ctx, ctx->cur_col);
    perform_blocking_syscall(ctx, target_row, 2);

    char label[32];
    snprintf(label, sizeof(label), "[retain:%s]", row_syscall_name(target_row));
    record_visit(ctx, target_row, ctx->cur_col, label, true);
}

/**
 * Full timeslice expiration (T >= t_c, runnable == true):
 * Spins on CPU until the kernel preempts at slice expiration,
 * demoting diagonally: (row, col) -> (min(row+1, 7), min(col+1, 7)).
 */
static void burn_and_demote(explorer_ctx_t *ctx, bool log_step)
{
    uint64_t slice_ns = (uint64_t)ctx->slices_us[ctx->cur_col] * 1000ULL;
    uint64_t min_expire_ns = (slice_ns * 90ULL) / 100ULL;
    uint64_t fallback_ns = slice_ns + 5000000ULL;
    uint64_t hard_cap_ns = (slice_ns * 4ULL > 250000000ULL) ? (slice_ns * 4ULL) : 250000000ULL;

    uint64_t total_start_ns = get_monotonic_ns();
    uint64_t slice_start_ns = total_start_ns;
    uint64_t prev_nivcsw = get_thread_nivcsw();
    volatile uint64_t acc = ctx->compute_sink;

    while (1) {
        for (int i = 0; i < 1024; i++) {
            acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL;
        }
        uint64_t now_ns = get_monotonic_ns();
        uint64_t cur_nivcsw = get_thread_nivcsw();

        if (cur_nivcsw > prev_nivcsw) {
            if ((now_ns - slice_start_ns) >= min_expire_ns)
                break;
            prev_nivcsw = cur_nivcsw;
            slice_start_ns = now_ns;
        }

        if (!ctx->use_buddy && (now_ns - slice_start_ns) >= fallback_ns)
            break;
        if ((now_ns - total_start_ns) >= hard_cap_ns)
            break;
    }
    ctx->compute_sink = acc;

    uint32_t next_row = (ctx->cur_row < GRID_NR_ROWS - 1) ? (ctx->cur_row + 1) : ctx->cur_row;
    uint32_t next_col = (ctx->cur_col < GRID_NR_COLS - 1) ? (ctx->cur_col + 1) : ctx->cur_col;
    record_visit(ctx, next_row, next_col, "[slice-expire]", log_step);
}

/**
 * Repeats the exact behavioral pattern of the current cell (cur_row, cur_col)
 * for dwell_ms milliseconds so the TUI and user can clearly observe the task
 * executing within that DSQ cell.
 */
static void dwell_in_current_cell(explorer_ctx_t *ctx, uint32_t dwell_ms)
{
    if (dwell_ms == 0)
        return;

    uint64_t end_ns = get_monotonic_ns() + (uint64_t)dwell_ms * 1000000ULL;

    if (ctx->cur_row == GRID_NR_ROWS - 1 && ctx->cur_col == GRID_NR_COLS - 1) {
        /* (7, 7): stay purely CPU-bound so every slice expiration stays in (7, 7) */
        while (get_monotonic_ns() < end_ns) {
            burn_and_demote(ctx, false);
        }
        return;
    }

    /* Direct-wakeup rows (0, 1, 2, 3, 5): repeat cell-preserving sleep/compute pattern */
    while (get_monotonic_ns() < end_ns) {
        if (ctx->cur_col > 0)
            burn_retention_window(ctx, ctx->cur_col);
        perform_blocking_syscall(ctx, ctx->cur_row, 20);
        record_visit(ctx, ctx->cur_row, ctx->cur_col, "[dwell]", false);
    }
}

static void print_stage_banner(const explorer_ctx_t *ctx, int stage_num, const char *title)
{
    if (ctx->quiet)
        return;
    printf("\n[Stage %d] %s\n", stage_num, title);
    fflush(stdout);
}

/**
 * Representative 5-stage demo tour covering all 8 rows and all 8 columns:
 *   1. Interactive promotion:   (3,3) -> (0,2) -> (0,1) -> (0,0)
 *   2. Y-axis syscall sweep:    (0,0) -> (1,0) -> (2,0) -> (3,0) -> (5,0) -> (3,0)
 *   3. CPU-bound demotion:      (3,0) -> (4,1) -> (5,2) -> (6,3) -> (7,4..7)
 *   4. Orthogonal workload:     (7,7) -> (0,7) -> (1,7) -> (2,7)
 *   5. Interactive recovery:    (2,7) -> (0,6) -> (0,5) -> ... -> (0,0)
 */
static void run_demo_tour(explorer_ctx_t *ctx)
{
    uint32_t step_dwell = ctx->dwell_ms;
    uint32_t brief_dwell = (step_dwell >= 3) ? (step_dwell / 3) : step_dwell;

    /* Stage 1: Initial default (3,3) -> walk left to highest priority shortest slice (0,0) */
    print_stage_banner(ctx, 1, "Interactive Promotion: walking left to Row 0, Col 0");
    move_left_to_row(ctx, 0); /* -> (0, 2) */
    dwell_in_current_cell(ctx, brief_dwell);
    move_left_to_row(ctx, 0); /* -> (0, 1) */
    dwell_in_current_cell(ctx, brief_dwell);
    move_left_to_row(ctx, 0); /* -> (0, 0) */
    dwell_in_current_cell(ctx, step_dwell);

    /* Stage 2: Syscall classification down Column 0 */
    print_stage_banner(ctx, 2, "Syscall Classification: shifting Y-axis across Rows 1, 2, 3, 5 (Col 0)");
    move_left_to_row(ctx, 1); /* -> (1, 0) poll */
    dwell_in_current_cell(ctx, step_dwell);
    move_left_to_row(ctx, 2); /* -> (2, 0) read */
    dwell_in_current_cell(ctx, step_dwell);
    move_left_to_row(ctx, 3); /* -> (3, 0) write */
    dwell_in_current_cell(ctx, step_dwell);
    move_left_to_row(ctx, 5); /* -> (5, 0) nanosleep */
    dwell_in_current_cell(ctx, step_dwell);
    move_left_to_row(ctx, 3); /* -> (3, 0) prepare CPU climb */

    /* Stage 3: Pure CPU-bound diagonal demotion across Rows 4, 5, 6, 7 */
    print_stage_banner(ctx, 3, "CPU-Bound Staircase: expiring full slices diagonally to (7,7)");
    for (int i = 0; i < 7; i++) {
        burn_and_demote(ctx, true); /* (3,0)->(4,1)->(5,2)->(6,3)->(7,4)->(7,5)->(7,6)->(7,7) */
    }
    dwell_in_current_cell(ctx, step_dwell + brief_dwell);

    /* Stage 4: Orthogonal long-slice + low-latency rows in Column 7 */
    print_stage_banner(ctx, 4, "Orthogonal Mode: latency-critical Rows 0, 1, 2 while keeping Col 7 slice");
    move_vertical_to_row(ctx, 0); /* -> (0, 7) */
    dwell_in_current_cell(ctx, step_dwell);
    move_vertical_to_row(ctx, 1); /* -> (1, 7) */
    dwell_in_current_cell(ctx, step_dwell);
    move_vertical_to_row(ctx, 2); /* -> (2, 7) */
    dwell_in_current_cell(ctx, step_dwell);

    /* Stage 5: Return horizontally from Col 7 back to Col 0 */
    print_stage_banner(ctx, 5, "Interactive Recovery: yielding early back across Col 6..0 in Row 0");
    for (int c = 6; c >= 0; c--) {
        move_left_to_row(ctx, 0);
        dwell_in_current_cell(ctx, (c == 0) ? step_dwell : brief_dwell);
    }
}

static void print_visitation_summary(const explorer_ctx_t *ctx, double elapsed_sec, pid_t tid)
{
    int unique_cells = 0;
    for (int r = 0; r < GRID_NR_ROWS; r++) {
        for (int c = 0; c < GRID_NR_COLS; c++) {
            if (ctx->visit_counts[r][c] > 0)
                unique_cells++;
        }
    }

    printf("\n========================================================================\n");
    printf(" Grid Explorer Demo Summary\n");
    printf("========================================================================\n");
    printf(" Process PID / Thread TID:     %d / %d\n", getpid(), tid);
    printf(" Total Elapsed Time:           %.3f seconds\n", elapsed_sec);
    printf(" Total Enqueue Cycles:         %llu\n", (unsigned long long)ctx->total_transitions);
    printf(" Unique Cells Traversed:       %d / %d (all 8 rows & 8 columns sampled)\n",
           unique_cells, GRID_NR_ROWS * GRID_NR_COLS);
    printf("------------------------------------------------------------------------\n");
    printf(" Cell Activity Matrix (Row = Latency Y, Col = Slice X):\n\n");
    printf("          C0    C1    C2    C3    C4    C5    C6    C7\n");
    printf("       +-----+-----+-----+-----+-----+-----+-----+-----+\n");

    for (int r = 0; r < GRID_NR_ROWS; r++) {
        printf("  R%-2d  |", r);
        for (int c = 0; c < GRID_NR_COLS; c++) {
            uint32_t cnt = ctx->visit_counts[r][c];
            if (cnt > 0)
                printf(" %3u |", cnt);
            else
                printf("   . |");
        }
        printf("\n");
    }
    printf("       +-----+-----+-----+-----+-----+-----+-----+-----+\n");
    printf("========================================================================\n");
    printf(" Tip: Run 'sudo ./bin/grid_sched -o events.log' (debug build) and filter:\n");
    printf("      grep 'pid=%d ' events.log | grep TASK_ENQUEUE\n", tid);
    printf("========================================================================\n");
}

int main(int argc, char *argv[])
{
    explorer_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    const uint32_t default_slices[GRID_NR_COLS] = {
        1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000
    };
    memcpy(ctx.slices_us, default_slices, sizeof(default_slices));

    ctx.target_cpu = 0;
    ctx.use_buddy = true;
    ctx.loops = 1;
    ctx.dwell_ms = 750;
    ctx.quiet = false;
    ctx.verbose = false;
    ctx.cur_row = DEFAULT_ROW;
    ctx.cur_col = DEFAULT_COL;

    atomic_init(&ctx.stop_flag, false);
    atomic_init(&ctx.wake_seq, 0);
    atomic_init(&ctx.wake_ack, 0);
    atomic_init(&ctx.wake_op, WAKE_NONE);
    atomic_init(&ctx.wake_hold_ms, 2);

    int opt;
    while ((opt = getopt(argc, argv, "c:d:q:i:BvQh")) != -1) {
        switch (opt) {
        case 'c':
            ctx.target_cpu = atoi(optarg);
            break;
        case 'd': {
            long val = strtol(optarg, NULL, 10);
            ctx.dwell_ms = (val >= 0) ? (uint32_t)val : 0;
            break;
        }
        case 'q':
            if (parse_slices_arg(optarg, ctx.slices_us) != 0) {
                fprintf(stderr, "Error: Invalid -q slice list '%s' (expected 8 positive us integers).\n",
                        optarg);
                return 1;
            }
            break;
        case 'i':
            ctx.loops = atoi(optarg);
            if (ctx.loops <= 0) ctx.loops = 1;
            break;
        case 'B':
            ctx.use_buddy = false;
            break;
        case 'v':
            ctx.verbose = true;
            break;
        case 'Q':
            ctx.quiet = true;
            break;
        case 'h':
            print_usage(argv[0]);
            return 0;
        default:
            print_usage(argv[0]);
            return 1;
        }
    }

    int nr_cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (ctx.target_cpu >= nr_cpus)
        ctx.target_cpu = (nr_cpus > 0) ? (nr_cpus - 1) : -1;

    if (pipe(ctx.poll_pipe) != 0 || pipe(ctx.read_pipe) != 0 || pipe(ctx.write_pipe) != 0) {
        perror("pipe");
        return 1;
    }

    fcntl(ctx.write_pipe[1], F_SETPIPE_SZ, 4096);
    set_fd_nonblock(ctx.write_pipe[0], true);

    pin_current_thread(ctx.target_cpu, "explorer");
    pid_t tid = get_tid();

    if (!ctx.quiet) {
        printf("========================================================================\n");
        printf(" Grid Explorer: Live Dynamic Scheduling Demo\n");
        printf("========================================================================\n");
        printf(" Process PID / TID:     %d / %d\n", getpid(), tid);
        printf(" Target CPU Pinning:    %s", (ctx.target_cpu >= 0) ? "CPU " : "DISABLED\n");
        if (ctx.target_cpu >= 0) printf("%d\n", ctx.target_cpu);
        printf(" Dwell Time / Cell:     %u ms\n", ctx.dwell_ms);
        printf(" Contention Buddy:      %s\n", ctx.use_buddy ? "ENABLED" : "DISABLED");
        printf(" Demo Tour Passes:      %d\n", ctx.loops);
        printf(" Slice Schedule (us):   ");
        for (int i = 0; i < GRID_NR_COLS; i++) {
            printf("%u%s", ctx.slices_us[i], (i < GRID_NR_COLS - 1) ? ":" : "\n");
        }
        printf("========================================================================\n");
        fflush(stdout);
    }

    pthread_t waker_th, buddy_th;
    if (pthread_create(&waker_th, NULL, waker_thread_func, &ctx) != 0) {
        perror("pthread_create(waker)");
        return 1;
    }
    if (ctx.use_buddy) {
        if (pthread_create(&buddy_th, NULL, buddy_thread_func, &ctx) != 0) {
            perror("pthread_create(buddy)");
            return 1;
        }
    }

    ctx.visit_counts[ctx.cur_row][ctx.cur_col]++;

    uint64_t t_start = get_monotonic_ns();
    for (int loop = 0; loop < ctx.loops; loop++) {
        if (!ctx.quiet && ctx.loops > 1)
            printf("\n=== Demo Pass #%d / %d ===\n", loop + 1, ctx.loops);
        run_demo_tour(&ctx);
    }
    uint64_t t_end = get_monotonic_ns();

    atomic_store_explicit(&ctx.stop_flag, true, memory_order_release);
    pthread_join(waker_th, NULL);
    if (ctx.use_buddy)
        pthread_join(buddy_th, NULL);

    close(ctx.poll_pipe[0]);
    close(ctx.poll_pipe[1]);
    close(ctx.read_pipe[0]);
    close(ctx.read_pipe[1]);
    close(ctx.write_pipe[0]);
    close(ctx.write_pipe[1]);

    double elapsed_sec = (double)(t_end - t_start) / 1e9;
    print_visitation_summary(&ctx, elapsed_sec, tid);
    return 0;
}
