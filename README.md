# Grid: A Multidimensional Multilevel Feedback Queue Scheduler

Grid is a multidimensional MLFQ scheduler implemented with `sched_ext` and eBPF
for the final project for CSE 506 @ Stony Brook University. The motivation behind
the design of this scheduler is a gap present in some scheduler designs that
couple latency-sensitivity and time slice duration. Grid seeks to treat these
properties orthogonally by using a two-dimensional grid of queues with each
axis representing a property. 

![Grid High Level Two-Dimensional Structure](/deliverables/presentation/mlfq_grid.png)

Grid is also modified to be fair by utilizing deficit round-robin (DRR) for
inter-row fairness and standard round-robin for intra-row fairness. Grid's
implementation was evaluated against Linux's EEVDF with results showing
that Grid does successfully treat latency-sensitivity and time slice duration
orthogonally and that, as a result, Grid outperforms EEVDF under certain workloads.
See [this report](/deliverables/report/build/final_report.pdf) for more details.

## Prerequisites and Build Instructions

Grid is implemented for Linux kernel v6.18.54 for Ubuntu 26.04, and it has not been
validated to work on other versions and distros. The Linux kernel is built to enable
`sched_ext` and other eBPF configurations. See [the Linux documentation](https://docs.kernel.org/scheduler/sched-ext.html) 
for instructions on enabling these features. 

This project was developed using `bpftool` v7.7, and other versions have not been
tested. This `bpftool` version can be installed on their [Github Releases Page](https://github.com/libbpf/bpftool/releases#release-v7.7.0). Make sure that
`bpftool` is in the `PATH` environment variables.

The following packages are also required for Grid and the benchmarks:

- `make`
- `automake`
- `libtool`
- `pkg-config`
- `libaio-dev`
- `libmysqlclient-dev`
- `libssl-dev`

Once installed, navigate to the base project directory where there is a
Makefile. There are two main recipes to build Grid:

- `make prod`: Builds the production-level Grid scheduler with debug statements and event tracking disabled
- `make debug`: Builds the Grid scheduler in debug made which enables debug statements and event tracking. This will add some additional overhead to the scheduler.

The user-space loader for Grid can now be found at `bin/grid_sched`. 

## Usage



## Project Structure

## Benchmarks

## AI Usage Disclosure