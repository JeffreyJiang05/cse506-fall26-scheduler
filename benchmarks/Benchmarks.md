# Benchmarks

## Basic Background

All `.out` files within any subdirectory of `benchmarks/data` is an output file for a benchmark
described below. The very top of these files MUST contain the following information in this order
with one line per item:

1. Timestamp of when the benchmark was executed
2. Kernel version
3. Name of CPU
4. Total number of cores in the CPU
5. The caches and their associated cache size

This section is followed by a line break and then the results of the benchmark described below.
This file typically results after data processing. These typically display final results.

## Does the Grid Scheduler Work?

### Research Question

Does the grid scheduler work? Does it adjust processes based on its performance characteristics?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_explorer.sh`

### Benchmark Description

Launch the grid scheduler that is built in `DEBUG` mode to enable event tracking and has output
event file log set to directory `benchmarks/data/explorer/events.log`. Once the scheduler is loaded,
run `benchmarks/explorer/explorer` and save the PID of this task. When the process is finished,
parse through `benchmarks/data/explorer/events.log` to track the order of cells within the grid the
process was placed within. Merge repeating consecutive placements into a single one. Print out
a list of the order of cells the process was dispatched onto into a file at 
`benchmarks/data/explorer/explorer.out`.

## Is the Grid Scheduler Starvation Free?

### Research Question

Is the Grid Scheduler Starvation Free? How does it compare to EEVDF?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_starvation.sh`

### Benchmark Description

Following the fairness and starvation co-scheduling methodology of Bouron et al. (§5.1), this benchmark pins a single-threaded CPU-bound `fibo` process (`-s -b 25000000`) and a multi-threaded `sysbench fileio` workload onto the same non-zero CPU core (`PIN_CPU=3`) so both run to completion under contention, first under Linux EEVDF and then under `scx_grid` (`prod` mode).

`fibo` runs alone for `SYSBENCH_DELAY_SEC` (`7` seconds) before `sysbench fileio` launches with `SYSBENCH_THREADS=40` threads (scaled down from 80 for a 4-core/8-thread consumer laptop CPU such as the i7-6700HQ), buffered random read/write I/O (`--file-num=16 --file-total-size=128M --file-test-mode=rndrw --file-fsync-freq=0`, without `O_DIRECT`), and a fixed total event count (`--events=2000000 --time=0`).

During execution, a persistent `python3` sampler pinned to a separate core polls `/proc/<pid>/task/*/schedstat` every `0.1` seconds while retaining per-TID high-water marks across exited worker threads so cumulative runtime remains monotonic. The beginning of the script exposes configuration variables for pinning, `fibo` length, `sysbench` thread/event/file parameters, and sampling/cool-down intervals. The sampled CSV data (`scheduler,time_sec,exec_ms,wait_ms,slices`) is stored at `benchmarks/data/starvation/fibo.out` and `benchmarks/data/starvation/sysbench.out`.

## Does the Grid Scheduler Load Balancing and Work Stealing Work?

### Research Question

Does the Grid Scheduler Load Balancing and Work Stealing Work?

### Benchmark Script

Benchmark implemented in `benchmark/scripts/eval_balancing.sh`

### Benchmark Description

`benchmark/scripts/eval_balancing.sh` begins by asking for sudo authentication via `sudo -v`. 

This benchmark involves two separate parts. The beginning of the script defines a variable that specifies
the total number of threads to be spawned for each core. This variable is called $k$ here.

The benchmark launches the grid scheduler with output event file set to `benchmarks/data/balancing/stealing.log`. 
After the scheduler is loaded, the first part can begin.

In the first part, let $N$ be the total number of CPUs available. This part begins with $k\times N$ processes
that begin pinned onto CPU 0. Each process spins on an empty loop. All spawned processes' PID are tracked. 
After a set amount of time, a `taskset` command unpins the processes on CPU 0. Now, wait for 120 seconds 
before terminating these programs. Terminate the grid scheduler here. From the events described in 
`benchmarks/data/balancing/stealing.log`, for each spawned PID, track which CPU that process was either dispatched to or 
running on by the end of each second. Aggregate the total number of these processes that were on each CPU. Store 
this data as a CSV in `benchmarks/data/balancing/stealing.out` with the header in the general format: time,cpu0,cpu1,...,cpu{N-1} 
where the total number of spawned processes are listed under their respective CPU.

For the second part, relaunch the grid scheduler with out event file set to `benchmarks/data/balancing/load_balance.log`.
Once the scheduler has started, spawn $N\times k$ total spinning processes like before but not pinned to any process.
Again keep track of the PIDs of each spawned process. After all processes are spawned, wait 30 seconds before terminating
all processes including the scheduler. Similar to the first part, from the `benchmarks/data/balancing/load_balance.log` file,
keep track of the total number of each spwaned process that were dispatched or running on a given CPU by the end of each
second. Save this data in the same format as for the first part except placed in `benchmarks/data/balancing/load_balance.out`.

## Does the Grid Scheduler Outperform EEVDF Generally in `schbench`?

### Research Question

Does the grid scheduler outperform EEVDF in `schbench`?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_schbench.sh`

### Benchmark Description

`benchmarks/scripts/eval_schbench.sh` begins by asking for sudo authentication via `sudo -v` because
sudo will be used later to launch the grid scheduler. If authenticated, the script defines
a couple of variables that will be used as parameters to `schbench` including variables for
the benchmarks `-m`, `-t`, `-F`, `-n`, `-r`, and finally `-w`. The `-t` variable dedicates
the starting number of worker threads per messaging threads. The `-m` flag specifies the
total number of message threads for the benchmark. This should by default be set to the number
of CPU cores on the system. Finally, there is another variable representing the step increase
for the number of worker threads. This should default to one.

The scripts starts with evaluating EEVDF. It will run `schbench` at `benchmarks/schbench/schbench`
using the variables but increasing the number of worker threads based on the step increase variable.
Between every successive run, wait at least 30 seconds to let the CPU cool down and return to a
normal state before launching the next test.

In the `.out` files generated by this benchmark, also log the variables set in the previous parts
for future use.

For each execution of `schbench` for EEVDF benchmark, record the min, 50th, 90th, 99th, and 99.9th percentile,
and max for the wakeup and request latencies. Also record the 20th, 50th, 90th percentile, min, and max of the
RPS statistic. Store this data as a CSV dumped into `benchmarks/data/schbench/EEVDF.out`. The CSV will have
the following header format:

`nr_workers`, `wakeup_min`, `wakeup_50th`, `wakeup_90th`, `wakeup_99th`, `wakeup_99_9th`, `wakeup_max`, `request_min`, `request_50th`, `request_90th`, `request_99th`, `request_99_9th`, `request_max`, `rps_min`, `rps_20th`, `rps_50th`, `rps_90th`, `rps_max`

Note that `nr_workers` is the number of worker threads per messaging thread.

Next, we will run the benchmark for the grid scheduler. This will involve running the grid scheduler
at `bin/grid_sched` in the background while noting the PID of this process so it can be terminated later.
Similar for the EEVDF, run `schbench` with the same parameters and increasing number of working threads
per messaging thread. Store this data as a CSV dumped into `benchmarks/data/schbench/grid.out` with the
same header as before.

## Does the Grid Scheduler Outperform EEVDF in `cpustress`?

### Research Question

Does the grid scheduler outperform EEVDF in `cpustress`?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_cpustress.sh`

### Benchmark Description

`benchmarks/scripts/eval_cpustress.sh` begins by asking for sudo authentication via `sudo -v` because
sudo will be used later to launch the grid scheduler. If authenticated, the script defines
a couple of variables that will be used as parameters to `cpustress` (which is found at 
`benchmarks/cpustress/cpustress`) including variables for the benchmarks. Specifically, there should
be variable for the starting number of threads per core. It should also allow a variable for specifying
`-i` and there should be a variable for `-s`. There should be an additional variable that represents
the step increase of the number of threads per core and an variable for the total number of iterations
of each "worker threads per CPU" value.

The scripts starts with evaluating EEVDF. It will run `cpustress` at `benchmarks/schbench/schbench`
using the variables but increasing the number of threads based on the step increase variable.
The benchmark should also run each "number of threads per core" a total of the number of iteration
times to reduce variance. Between every successive run, wait at least 10 seconds to let the CPU cool 
down and return to a normal state before launching the next test.

In the `.out` files generated by this benchmark, also log the variables set in the previous parts
for future use.

For each execution of `cpustress` for EEVDF benchmark, note the elapsed real time for completion and the
compute throughput. Between all the iterations, compute the average real time for completion and
average compute throughput. Store this data as a CSV into `benchmarks/data/cpustress/EEVDF.out`. The
CSV will have the following header:

`nr_workers_per_cpu`, `avg_rt`, `avg_throughput`

Next, we will run the benchmark for the grid scheduler. This will involve running the grid scheduler
at `bin/grid_sched` in the background while noting the PID of this process so it can be terminated once the
benchmark completes. Similar for the EEVDF, run `cpustress` with the same parameters and increasing number 
of working threads per messaging thread. Store this data as a CSV dumped into 
`benchmarks/data/cpustress/grid.out` with the same header as before.

## Does the Grid Scheduler Handle High-Latency Short-Running Processes Better Than EEVDF?

### Research Question

Does the grid scheduler handle high-latency-tolerant, short-running processes (periodic `nanosleep` workers) better than EEVDF without disrupting background batch throughput or latency-sensitive tasks?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_high_lat_short.sh`

### Benchmark Description

`benchmarks/scripts/eval_high_lat_short.sh` begins by requesting sudo authentication via `sudo -v` for launching the grid scheduler, and ensures both `bin/grid_sched` (`prod` mode) and `benchmarks/synthetic/synthetic` are built. At the top of the script, customizable variables control the `synthetic` parameters (`CL_WORKERS`, `BATCH_WORKERS`, `COMPUTE_OPS`, `ITERATIONS`, `PERIOD_MS`, the sleepy-worker sweep `START_SLEEPY`/`END_SLEEPY`/`STEP_SLEEPY` controlling `-s`, `TRIALS`, and `COOL_DOWN_SEC`).

The script first evaluates EEVDF by sweeping `-s` from `START_SLEEPY` to `END_SLEEPY` in increments of `STEP_SLEEPY`, executing `./benchmarks/synthetic/synthetic -q` for `TRIALS` iterations at each step with `COOL_DOWN_SEC` waits between runs. It logs the Basic Background system header and benchmark configuration variables, parses aggregate compute throughput (`mops`, in MOps/sec) and `CLWorker` wakeup latency statistics (`min`, `mean`, `p50`, `p95`, `p99`, `max` in $\mu\text{s}$), averages them across `TRIALS`, and writes a CSV to `benchmarks/data/high_lat_short/EEVDF.out` with header:

`nr_sleepy_workers,avg_mops,avg_min_us,avg_mean_us,avg_p50_us,avg_p95_us,avg_p99_us,avg_max_us`

Next, the script launches `bin/grid_sched` (`prod` mode) in the background (recording its PID for cleanup upon completion or exit), executes the identical `-s` sweep under the same parameters and cool-down intervals, and writes the averaged CSV results to `benchmarks/data/high_lat_short/grid.out` with the same header format.

## Does the Grid Scheduler Handle Low-Latency Long-Running Processes Better Than EEVDF?

### Research Question

Does the grid scheduler handle low-latency, long-running processes (compute-heavy `futex`-synchronized workers) better than EEVDF under background batch contention?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_low_lat_long.sh`

### Benchmark Description

`benchmarks/scripts/eval_low_lat_long.sh` begins by requesting sudo authentication via `sudo -v` for launching the grid scheduler, and ensures both `bin/grid_sched` (`prod` mode) and `benchmarks/synthetic/synthetic` are built. At the top of the script, customizable variables control the `synthetic` parameters: `-b` (`BATCH_WORKERS`, default `nr_cpus` to saturate all CPU cores), `-s` (`SLEEPY_WORKERS`, default `0`), `-w` (`COMPUTE_OPS`, default `20000` so `futex`-woken tasks execute long compute bursts), `-i` (`ITERATIONS`), `-p` (`PERIOD_MS`), the worker sweep (`START_CL`, `END_CL`, `STEP_CL` controlling `-c`), `TRIALS` (repetitions per `-c` step to reduce variance), and `COOL_DOWN_SEC` (at least `10` seconds between successive runs).

The script first evaluates EEVDF by sweeping `-c` from `START_CL` to `END_CL` in increments of `STEP_CL`, executing `./benchmarks/synthetic/synthetic -q` for `TRIALS` iterations at each step with `COOL_DOWN_SEC` waits between runs. It logs the Basic Background system header and benchmark configuration variables, parses the `CLWorker` wakeup latency statistics (`min`, `mean`, `p50`, `p95`, `p99`, `max` in $\mu\text{s}$) and aggregate compute throughput (`mops`, in MOps/sec), averages them across `TRIALS`, and writes a CSV to `benchmarks/data/low_lat_long/EEVDF.out` with header:

`nr_cl_workers,avg_min_us,avg_mean_us,avg_p50_us,avg_p95_us,avg_p99_us,avg_max_us,avg_mops`

Next, the script launches `bin/grid_sched` (`prod` mode) in the background (recording its PID for cleanup upon completion or exit), executes the identical `-c` sweep under the same parameters and cool-down intervals, and writes the averaged CSV results to `benchmarks/data/low_lat_long/grid.out` with the same header format.

## Does the Timeslice Configuration Largely Determine Grid Scheduler Tail Latency?

### Research Question

Does the grid scheduler's column timeslice configuration largely determine its tail wakeup latency under the `high_lat_short` contention workload?

### Benchmark Script

Benchmark implemented in `benchmarks/scripts/eval_timeslice_tail.sh`

### Benchmark Description

`benchmarks/scripts/eval_timeslice_tail.sh` begins by requesting sudo authentication via `sudo -v` and ensures both `bin/grid_sched` (`prod` mode) and `benchmarks/synthetic/synthetic` are built. At the top of the script, customizable variables define the `high_lat_short` workload parameters (`CL_WORKERS`, `BATCH_WORKERS`, `COMPUTE_OPS`, `ITERATIONS`, `PERIOD_MS`, `START_SLEEPY`/`END_SLEEPY`/`STEP_SLEEPY` controlling `-s`, `TRIALS`, and `COOL_DOWN_SEC`) alongside two column timeslice vectors: `DEFAULT_SLICES` (`500:1000:2000:4000:8000:16000:32000:64000`, the built-in default) and `SHORT_SLICES` (`500:1000:1500:2000:3000:4000:6000:8000`, the shortened distribution from `eval_high_lat_short.sh`).

The script first launches `bin/grid_sched` (`prod` mode) with its default timeslice configuration, runs the `-s` sweep across `TRIALS` repetitions per step with `COOL_DOWN_SEC` waits, logs the Basic Background system header and active configuration, and writes the averaged `synthetic -q` CSV results to `benchmarks/data/timeslice_tail/default.out` with header:

`nr_sleepy_workers,avg_mops,avg_min_us,avg_mean_us,avg_p50_us,avg_p95_us,avg_p99_us,avg_max_us`

After stopping `grid_sched` and waiting `COOL_DOWN_SEC`, the script relaunches `bin/grid_sched` (`prod` mode) passing the shortened timeslice configuration via `-q`, runs the identical `-s` sweep under the same parameters, and writes the averaged CSV results to `benchmarks/data/timeslice_tail/short.out` with the same header format.


