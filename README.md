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

Once installed, pull this project and initialize any submodules using
the following command:

```
# For HTTPS
git clone --recurse-submodules https://github.com/JeffreyJiang05/cse506-fall26-scheduler.git

# For SSH
git clone --recurse-submodules git@github.com:JeffreyJiang05/cse506-fall26-scheduler.git
```

Now, navigate to the base project directory where there is a Makefile. There 
are two main recipes to build Grid:

- `make prod`: Builds the production-level Grid scheduler with debug statements and event tracking disabled
- `make debug`: Builds the Grid scheduler in debug made which enables debug statements and event tracking. This will add some additional overhead to the scheduler.

The user-space loader for Grid can now be found at `bin/grid_sched`. 

## Usage

Launching Grid will require super user permissions.

The command line options for `grid_sched` is:

```
The grid scheduler: A multidimensional multilevel feedback queue scheduler.

Usage: ./bin/grid_sched [-h] [-t] [-o log-file] [-l config-file] [-q config-file] [-d config-file]

  -l config-file  Configuration file for the latencies (in us) for each row of the DSQ grid
  -q config-file  Configuration file for the time slices (in us) for each column of the DSQ grid
  -d config-file  Configuration file for the DRR quanta (in us) for each row of the DSQ grid
  -o log-file     Output file to store scheduler event log
  -t              Launch interactive ncurses TUI
  -h              Display this help and exit
```

The most useful flag is the text-based user interface provided by `grid_sched`. If set,
the user-space loader will launch a TUI that allows navigation between different pages
containing information about the scheduler such as an event log, number of tasks
in the scheduler, and number of tasks per grid and per cell. 

The configuration files are paths to files which are formatted in a colon separated list of non-negative values such as `100:200:300:400:500:600:700:800`.

## Project Structure

The key directories in the project is structured as follows:

```
.
├── Makefile
├── README.md
├── benchmarks
├── deliverables
├── include
├── libbpf
├── scripts
└── src
```

- The `Makefile` contain the recipes for building the scheduler and benchmarks.
- `benchmarks` is a directory containing the synthetic programs and external benchmarks. It also contain the scripts used for experiments.
- `deliverables` contains various PDFs including the project report and presentation slides
- `include` and `src` contains the project source and header files
- `libbpf` is a git submodule that is used in the build

## Benchmarks

Benchmarks are found in the `benchmarks` directory. The structure of this
directory is as follows:

```
benchmarks/
├── Benchmarks.md
├── Makefile
├── cpustress
├── explorer
├── fibo
├── i7-6700HQ_Artifacts
│   ├── balancing
│   │   ├── load_balance.out
│   │   └── stealing.out
│   ├── high_lat_short
│   │   ├── EEVDF.out
│   │   └── grid.out
│   ├── low_lat_long
│   │   ├── EEVDF.out
│   │   └── grid.out
│   ├── starvation
│   │   ├── fibo.out
│   │   └── sysbench.out
│   └── timeslice_tail
│       ├── default.out
│       └── short.out
├── schbench
├── scripts
│   ├── common.sh
│   ├── eval_balancing.sh
│   ├── eval_cpustress.sh
│   ├── eval_explorer.sh
│   ├── eval_high_lat_short.sh
│   ├── eval_low_lat_long.sh
│   ├── eval_schbench.sh
│   ├── eval_starvation.sh
│   └── eval_timeslice_tail.sh
├── synthetic
└── sysbench
```

- `Makefile` contains the build recipes to build any of the programs required for the benchmarks
- `schbench` and `sysbench` are external benchmarks. These git submodules should have been initialized when the repository is pulled.
- `cpustress`, `explorer`, `fibo`, and `synthetic` are programs that can be compiled for the benchmarks. Each directory contains a `README.md` file that describes the program.
- `scripts/eval_*.sh` are the specific scripts for an experiment. The results of these scripts are put into a directory at `benchmarks/data`. These scripts will ask for `sudo` permission. Additionally, these scripts are tuned for a machine running an  i7-6700HQ CPU. Some experiment may take upwards to an hour to complete and should be monitored.
- `Benchmarks.md` describes the specific experiments performed in each experiment and their respective script.
- `i7-6700HQ_Artifacts` contain the specific data from running the experiments on a bare-metal Linux devices with an i7-6700HQ CPU. This data is used for the final report.

You do not need to directly use the `Makefile` in the `benchmarks` subdirectory. There
is a `benchmarks` build recipe at the project-level `Makefile` which will build
all necessary benchmark programs. 

## AI Usage Disclosure

Generative AI was used heavily during the implementation of this project. However, the core design of the scheduler and the benchmarks were my own ideas. AI was used to
implement large amounts of code, and all generated code was manually reviewed. For
the report, generative AI was used to create the plots and TikZ graphics. These
results were also validated to match the data in `benchmarks/i7-6700HQ_Artifacts`.
Generative AI was not used to write the final report and for the analysis, but was used to find grammatical mistakes to polish the report.