# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repo is

C++ benchmark harness for studying **memory-bus contention** between concurrently running compute jobs on a multi-socket Intel Xeon server, and for executing job schedules (produced externally by greedy / GA / irace schedulers) to measure their real makespan. Code comments, log messages and script output are mostly in Russian.

There is no build system, test suite or linter: each directory is a standalone experiment with its own `compile-*.sh` producing `a.out` (or a named `.out`), and a `run.sh`. Everything targets Linux on the experiment server; nothing builds on Windows.

## Building and running

Each experiment directory has up to two compile scripts (the README's `./compile.sh` is outdated):

- `compile-def.sh` — `g++` build. In the actively used directories (`tbb-runner-project`, `tbb-parallel-runner`, `config-runner`, `collect-dispersion`, `tbb-runner`) it links MKL/TBB from hard-coded paths under `/home/sosnovskaya/.local/{include,lib}` on the server. Older dirs (`execution-statistics`, `schedule-executor`, `bus-bandwidth-collector`) link OpenBLAS/LAPACKE instead (this is the variant the `Dockerfile` builds).
- `compile-mkl.sh` — Intel `dpcpp` build with `-DMKL_ILP64` against `${MKLROOT}`.

`common/Jobs.hpp` switches on `MKL_ILP64`: defined → includes `mkl.h`; otherwise uses `cblas64.h`/`lapacke.h` and shims `mkl_malloc`/`mkl_free` to `malloc`/`free`.

Measurement prerequisites (from README): Turbo Boost and Hyper-Threading disabled, CPU frequency fixed, `lscpu` and `numactl` available. Runs are pinned with `numactl -m 0 -N 0` (or node 1).

Main entry points currently in use:

```bash
# Schedule/project runner (compile-def.sh builds TbbRunnerParallel2.cpp -> a_parallel.out)
cd tbb-runner-project && bash compile-def.sh
./a_parallel.out <projects_dir> <results_file> [--parallel] [--pieces=K] [--auto|--simple] [--threads] > run.log

# "Natural" oneTBB parallelization of a project (no schedule, runtime decides everything)
cd tbb-parallel-runner && bash compile-def.sh
./a.out <projects_dir> <results_file> > run.log

# TBB flow graph between jobs + MKL TBB threading layer (libmkl_tbb_thread) inside each call, one shared 4-worker arena
cd tbb-mkl-runner && bash compile-def.sh
bash run.sh <projects_dir> <results_file> > run.log

# "Natural" OpenMP parallelization (omp task per job, taskloop over data, MKL sequential), g++ -fopenmp
cd openmp-parallel-runner && bash compile-def.sh
bash run.sh <projects_dir> <results_file> > run.log

# Co-run slowdown measurement for job mixes
cd config-runner && bash compile-def.sh
./a.out --jobs "COPY:60:2,XPY:48:2"      # TYPE:SIZE:CORES,...
python3 gen_configs.py && ./run.sh       # batch over a configs file -> results_configs*.txt
python3 checker/compute_slowdown.py      # predicted vs actual slowdown model

# Per-job LLC/perf statistics by core count
cd collect-dispersion && bash compile-def.sh && ./run_all_sizes.sh SUM 60 84 MUL 600 660
```

`tbb-runner-project/run.sh` (`./a.out`) is stale relative to its compile script's output name.

## Architecture

**Jobs (`common/`)** — the shared workload library, included by every experiment via `#include "../common/Jobs.hpp"`.
- `Job` is the abstract base: `getType()`, `getSize()`, `getJobId()` (= `"<SIZE>_<TYPE>"`), `execute(...)`, `copy()`. Each job runs 100 iterations of one MKL vector op over a preallocated array whose length is `size` scaled by a per-type factor.
- Job types (by `getType()` string): `ERF`, `TGAMMA`, `POW`, `SQRTX` (VML, compute-heavy) and `COPY`, `SUM`, `XPY`, `DOT` (BLAS-1, bus-heavy). Type strings are what appear in input files and result names; factories mapping strings → classes live in each runner (e.g. `makeJob` in `config-runner/Runner.cpp`).
- `JobsParallel.hpp` is a parallel-capable copy of `Jobs.hpp` that adds `getScaledSize()` and `executeRange(begin, end, iteration)` so a single job can be split by data range in `tbb::parallel_for`. Changes to job semantics generally need to be mirrored in both headers.
- `ExecutionFlag.hpp` holds a global `volatile bool` used for coordinated start/stop.

**Core topology is hard-coded** in the runners: compute cores `{0, 1, 4, 5}` on socket 0 (die pairs `{0,4}` and `{1,5}` share L2), orchestrator thread on core 6 (socket 1). Threads are pinned via `sched_setaffinity` / a `tbb::task_scheduler_observer` (`PinningObserver`) keyed on arena slot index. Keeping all work on one socket is deliberate — it is what creates the bus contention being studied.

**Project / schedule file format** (consumed by `tbb-runner-project` and `tbb-parallel-runner`; one file per project in a directory):

```
JOBS N        then N lines: <id> <TYPE> <SIZE>
DEPS M        then M lines: <pred> <succ>          (partial order, may be 0)
ORDER N       then N ids: priority permutation     (optional; absent = baseline run)
MODES N       then N lines: <id> <cores>           (optional; cores per job, default 1)
```

Sections after `JOBS` are parsed by tag in any order. The runner builds a `tbb::flow::graph` with one `continue_node` per job and edges from `DEPS`; `ORDER` is mapped to node priorities, so the same engine runs both the baseline (TBB chooses order) and a given schedule (list scheduling by priority). Output is a results file of `<project> <makespan_ms>` lines plus a verbose per-job start/end log on stdout.

**Data directories are committed**: input series (`examples*`, `two-chain-series*`, `*_schedules*`, `greedy_*`) and their `*_results*.txt` / `*_run.log` outputs live next to the runner. Typical workflow (see git log) is: commit a new series/schedules dir, run on the server, commit the results and log with matching names.

**Legacy experiments**: `execution-statistics` (all job combinations × 30 runs, stats), `tbb-runner` (generated job sets with partial-order types), `schedule-executor` (older matrix-based schedule format in `input/`, documented in README.md), `bus-bandwidth-collector` (VTune vs. custom bus-usage estimate), `helper-scripts/histogram-builder`. `tbb-runner-project/TbbRunner.cpp`, `TbbRunner2.cpp`, `TbbRunnerParallel.cpp` are earlier versions of `TbbRunnerParallel2.cpp`.
