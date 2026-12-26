# OptiGuard — Out-of-Tree LLVM IR Optimization & Profiling Pass

[![OptiGuard CI](https://github.com/Sajal1coder/optiguard-llvm/actions/workflows/ci.yml/badge.svg)](https://github.com/Sajal1coder/optiguard-llvm/actions/workflows/ci.yml)

OptiGuard is an out-of-tree **C++20 LLVM New Pass Manager (NPM)** plugin (`libOptiGuard.so`) paired with a minimal C profiling runtime (`liboptiguard_rt.a`). It targets LLVM 18+ / 19+ and builds cleanly with `-Wall -Wextra -Werror`.

## Passes

| Pass Name | Scope | Class | Description |
| :--- | :--- | :--- | :--- |
| `optiguard-dce` | `Function` | `optiguard::RedundantGuardElimPass` | Eliminates redundant conditional branches and bounds checks proven statically true/false via `DominatorTree` edge predicates, exact constant-range/interval implication, transitive relational chains, `LoopInfo`, and `ScalarEvolution` (SCEV). |
| `optiguard-prof` | `Module` | `optiguard::HotPathProfilerPass` | Injects atomic-free `i64` basic-block execution counters after PHI nodes / landing pads and emits a module constructor + `atexit` hook calling `liboptiguard_rt.a` to print the top-10 hottest blocks (`table`, `json`, or `csv`). |

## Repository Layout

```text
optiguard-llvm/
├── .github/workflows/ci.yml      # GitHub Actions CI (ubuntu-24.04 + LLVM 18)
├── CMakeLists.txt                # Out-of-tree plugin, runtime, and lit target
├── include/
│   ├── RedundantGuardElim.h      # FunctionPass header (PassInfoMixin)
│   └── HotPathProfiler.h         # ModulePass header (PassInfoMixin)
├── src/
│   ├── PluginRegister.cpp        # llvmGetPassPluginInfo() & PassBuilder hooks
│   ├── RedundantGuardElim.cpp    # DominatorTree + SCEV guard elimination logic
│   └── HotPathProfiler.cpp       # Counter injection & exit-hook registration
├── runtime/
│   └── profiler_rt.c             # Minimal C runtime (top-10 / JSON / CSV dump)
├── test/
│   ├── lit.site.cfg.py.in        # CMake-configured lit site parameters
│   ├── lit.cfg.py                # llvm-lit configuration
│   ├── redundant_icmp.ll         # Dominating / stronger / negated icmp checks
│   ├── loop_bounds.ll            # Transitive & SCEV loop-bound elimination
│   ├── negative_alias.ll         # Soundness: aliased reload, signedness, merge
│   └── profiler_inject.ll        # Counter injection, PHI safety, atexit hook
├── benchmarks/
│   ├── array_bounds_bench.c      # Tight-loop workload with defensive checks
│   └── run_benchmarks.py         # Compares -O2, -O3, and -O2 + OptiGuard
└── README.md
```

## Pass Pipeline Diagram

```mermaid
flowchart LR
    A["Input C / LLVM IR"] --> B["PassBuilder (NPM)"]
    B --> C["optiguard-dce (FunctionPass)"]
    C --> C1["DominatorTree Pre-Order Walk\n(Edge-Dominated Predicate Stack)"]
    C1 --> C2["Interval + Transitive\nImplication & SCEV Query"]
    C2 --> C3["ConstantFoldTerminator +\nEliminateUnreachableBlocks"]
    C3 --> D["verifyFunction / -passes=verify"]

    B --> E["optiguard-prof (ModulePass)"]
    E --> E1["Global i64 Counter Arrays\nper Non-Declaration Function"]
    E1 --> E2["Non-Atomic load-add-store\nat getFirstInsertionPt()"]
    E2 --> E3["@__optiguard_init ctor +\natexit(@__optiguard_report)"]
    E3 --> F["Link liboptiguard_rt.a\n(Top-10 / JSON / CSV Dump)"]
```

## Prerequisites (Linux / WSL2 / Docker)

- LLVM 18+ or 19+ development package (`llvm-dev`, `clang`, `opt`, `FileCheck`)
- CMake 3.20+ and Ninja
- Python 3 + `lit` (`llvm-lit`)
- `linux-perf` (`perf stat`) for hardware counter benchmarking

## Build

```bash
cmake -S . -B build -G Ninja -DLLVM_DIR="$(llvm-config --cmakedir)"
cmake --build build
```

Artifacts produced in `build/`:
- `build/libOptiGuard.so` — loadable LLVM New Pass Manager plugin
- `build/liboptiguard_rt.a` — minimal C profiling runtime

## Usage

### Run Passes Explicitly via `opt`

```bash
# Redundant guard elimination + IR verification
opt -load-pass-plugin=./build/libOptiGuard.so \
    -passes="optiguard-dce,verify" \
    -S input.ll -o output.ll

# Print eliminated-guard statistic
opt -load-pass-plugin=./build/libOptiGuard.so \
    -passes="optiguard-dce,verify" -stats \
    -disable-output input.ll

# Hot-path profiling instrumentation
opt -load-pass-plugin=./build/libOptiGuard.so \
    -passes="optiguard-prof,verify" \
    -S input.ll -o instrumented.ll
```

### Run Automatically Inside `clang`

```bash
clang -O2 -fpass-plugin=./build/libOptiGuard.so \
      benchmarks/array_bounds_bench.c -o bench_optiguard
```

### Run Instrumented Binary with `liboptiguard_rt.a`

```bash
clang -O2 -S -emit-llvm benchmarks/array_bounds_bench.c -o bench.ll
opt -load-pass-plugin=./build/libOptiGuard.so \
    -passes="optiguard-prof,verify" -S bench.ll -o bench_prof.ll
clang -O2 bench_prof.ll ./build/liboptiguard_rt.a -o bench_prof

# Default top-10 table to stderr
./bench_prof 1024 100

# JSON or CSV output to a file
OPTIGUARD_FORMAT=json OPTIGUARD_OUTPUT=profile.json ./bench_prof 1024 100
OPTIGUARD_FORMAT=csv  OPTIGUARD_OUTPUT=profile.csv  ./bench_prof 1024 100
```

## Verification

### 1. IR Regression Suite (`llvm-lit` + `FileCheck`)

```bash
cmake --build build --target check-optiguard
```

### 2. IR Soundness Check

```bash
opt -load-pass-plugin=./build/libOptiGuard.so \
    -passes="optiguard-dce,verify" \
    -disable-output test/redundant_icmp.ll
```

### 3. Benchmarks (`perf stat`)

```bash
python3 benchmarks/run_benchmarks.py
```

## Sample Before / After LLVM IR Diff (`optiguard-dce`)

From `test/loop_bounds.ll` (`@loop_transitive_bounds`), where `%pre` establishes `%n <=u %len` and the loop header guarantees `%i <u %n`:

```diff
 loop.body:
-  %bcheck = icmp ult i64 %i, %len
-  br i1 %bcheck, label %loop.latch, label %trap
+  br label %loop.latch

 loop.latch:
   %gep = getelementptr inbounds i64, ptr %arr, i64 %i
   %val = load i64, ptr %gep
   %sum.next = add i64 %sum, %val
   %i.next = add nuw nsw i64 %i, 1
   br label %loop.header
-
-trap:
-  ret i64 -1
```

## Benchmark Results

Measured in Ubuntu 24.04 (LLVM 18.1.3) via:

```bash
python3 benchmarks/run_benchmarks.py --iters 1500000 --stage1-iters 120000 --prof-iters 5000 --runs 3 --compile-runs 5
```

- Verified identical Stage 1 checksum (`n=4096, iters=120000`): `checksum=64389120000`
- Verified identical Stage 2 checksum (`n=4096, iters=1500000`): `checksum=804864000000`
- Because Linux `perf` hardware counters are unavailable inside Docker Desktop, dynamic counts below are measured directly with OptiGuard's own `optiguard-prof` runtime (`OPTIGUARD_FORMAT=json`). On bare-metal Linux with `perf`, `run_benchmarks.py` also appends a hardware-counter table automatically.

### Table 1: Redundant Guard Elimination (`mem2reg` baseline vs `optiguard-dce`)

Dynamic basic-block and conditional-branch counts were collected at `n=4096, iters=5000` via `optiguard-prof`; wall times were measured at `n=4096, iters=120000` (median of 3 runs, `-O0` codegen so LLVM does not mask the guard-elimination delta).

| Pipeline | Static Instrs | Static `icmp` | Static `br i1` | Basic Blocks | Dynamic BB Execs | Dynamic Cond-Br Execs | Wall Time (`-O0` codegen) | Pass Time |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `mem2reg` | 103 | 14 | 14 | 41 | 122,905,001 | 81,930,001 | 628.02 ms | 10.1 ms |
| `mem2reg,optiguard-dce` | 97 (-5.83%) | 12 (-14.29%) | 12 (-14.29%) | 39 (-4.88%) | 122,905,001 (+0.00%) | 40,970,001 (-49.99%) | 559.63 ms (-10.89%) | 15.0 ms |
| `mem2reg,simplifycfg` | 89 | 14 | 11 | 26 | 102,423,195 | 81,934,099 | 556.52 ms | 10.3 ms |
| `mem2reg,optiguard-dce,simplifycfg` | 81 (-8.99%) | 12 (-14.29%) | 9 (-18.18%) | 22 (-15.38%) | 61,463,197 (-39.99%) | 40,974,100 (-49.99%) | 446.78 ms (-19.72%) | 16.4 ms |

**Key takeaway:** On `array_bounds_bench.c`, `optiguard-dce` eliminates both the redundant inner `data == NULL` check and the transitive `i >= cap` bounds check, cutting **40,960,000 dynamic conditional branch executions (-49.99%)**, **40,959,998 dynamic basic-block executions (-39.99% with `simplifycfg`)**, and **19.72% wall time** (`556.52 ms` → `446.78 ms`).

### Table 2: Production Pipeline (`-O2` vs `-O2 + OptiGuard` vs `-O3`)

Measured at `n=4096, iters=1500000` (median of 3 runtime runs / 5 compile runs).

| Configuration | Static Instrs | Static `icmp` | Static `br i1` | Wall Time | vs `-O2` | Compile Time | vs `-O2` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `-O2` | 97 | 13 | 11 | 711.61 ms | +0.00% | 60.7 ms | +0.00% |
| `-O2 + OptiGuard` | 97 | 13 | 11 | 724.50 ms | +1.81% | 68.9 ms | +13.57% |
| `-O3` | 97 | 13 | 10 | 700.34 ms | -1.58% | 59.4 ms | -2.16% |

**Zero runtime regression confirmed:** `diff -u` of the emitted LLVM IR from `clang -O2` and `clang -O2 -fpass-plugin=./build/libOptiGuard.so` is empty (**byte-for-byte identical IR** and identical checksum `checksum=804864000000`). The small wall-time spread across 3 runs inside Docker is container CPU scheduling noise; compile time adds only `+8.2 ms` to load the plugin and run the analysis over the module.
