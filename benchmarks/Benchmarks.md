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

Benchmark implemented in `benchmark/scripts/eval_starvation.sh`

### Benchmark Description

This benchmark involves two processes, `fibo` and `sysbench`. The specific `sysbench` benchmark I am
interested in is the fileIO benchmark involving the database. During the execution of `fibo` and `sysbench`,
periodically track the number of real time of each of these programs. By periodically, track the real time
at every tenth of a second. 

The beginning of the script contains variables controlling the relevant flags of each commands to allow
for customization. The tracked real times for `fibo` is stored at `benchmarks/data/starvation/fibo.out`
and for `sysbench` is stored at `benchmarks/data/starvation/sysbench.out`.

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
