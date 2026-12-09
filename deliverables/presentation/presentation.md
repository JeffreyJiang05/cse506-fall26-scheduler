---
title:
- Grid -- A Multidimensional Multilevel Feedback Queue Scheduler
author:
- Jeffrey Jiang
date:
- December 11, 2026
header-includes:
- \usepackage{caption}
- \captionsetup[figure]{labelformat=empty}
---

# Grid Scheduler Design Principles

- Some schedulers (e.g. FreeBSD's `ULE`) classify tasks into interactive and batch tasks
    - Interactive tasks are latency-sensitive that runs in short bursts
    - Batch tasks are latency-insensitive and runs in long bursts
    - What about latency-sensitive long-burst (LS-LB) or latency-insensitive short-burst (LI-SB) tasks?
    - `grid` addresses this gap by treating latency-sensitivity and timeslice duration orthogonally!

- Like EEVDF, a fair scheduler. No starvation.
    - Enforced by `sched_ext` watchdog

# Grid Scheduler Data Structure

- Treat latency-sensitivity and time slice duration orthogonally by treating each as an independent variable.
    - Natural 2D grid emerges
- Per-CPU grid
    - Each cell of the grid is a DSQ with properties based on its row and column position
    - Rows -- Soft latency requirement
    - Columns -- Timeslice duration

![\ ](mlfq_grid.png){ width=200px }

# Grid Queue Selection

- Scheduling now involves selecting the **row** and **column** of the grid to place a task in.
    - Allows orthogonal policy decision to individually select the row and the column.
- Latency-sensitivity (Row) Policy
    - Use eBPF tracepoint to intercept blocking system calls to tag tasks before they sleep.
    - `sched_ext` eBPF reads this tag to determine the row to select.
    - Specific system calls are assigned to specific rows.
- Timeslice Duration (Column) Policy
    - Based on the fraction of previous timeslice consumed before preempting or sleeping.
    - If task not preempted and less than half is consumed, decrease the column.
    - If task not preempted and entire timeslice consumed, increase the column.

# Scheduling and Fairness

- Aiming for fairness, but MLFQ is not fair!
    - **Solution**: Modify MLFQ!
- Provide inter-row fairness using a deficit round-robin.
    - Each row has a deficit counter and a DRR quantum
    - Counter is the budget; timeslice is the cost; DRR Quantum is the salary
- Provide intra-row fairness using standard round-robin.
- Search row-by-row and then column-by-column for first task that can be paid for.

- Other scheduler components such as load balancing and preemption is discussed in the report.

# Demonstration Workload

- Presentation performed on an Intel Core i9-12900HK machine.
    - $10$ cores with $2$ processing units per core $\rightarrow$ $20$ CPUs
    - Has 12 performance cores and 8 efficiency cores
    - Per-core caches -- L1i: 32KB; L1d: 48KB; L2: 1280KB
    - Shared last level cache -- L3: 24MB
- Demonstration performed in WSL2 Ubuntu 24.04 based on Linux kernel v6.18.54.
- Performance evaluation performed on bare-metal Linux machine with an i7-6700HQ CPU in report.
- Workload for demonstration:
    - `explorer`: Performs various phases to traverse different cells in the grid
    - `cpustress`: Launches large amount of compute-bound tasks to be scheduled
    - See report for more details on these benchmarks and analysis of data.

