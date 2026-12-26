# OptiGuard — Out-of-Tree LLVM IR Optimization & Profiling Pass

OptiGuard is an out-of-tree **C++20 LLVM New Pass Manager (NPM)** plugin (`libOptiGuard.so`) paired with a minimal C profiling runtime (`liboptiguard_rt.a`). It targets LLVM 18+ / 19+ and builds cleanly with `-Wall -Wextra -Werror`.

## Passes

| Pass Name | Scope | Class | Description |
| :--- | :--- | :--- | :--- |
| `optiguard-dce` | `Function` | `optiguard::RedundantGuardElimPass` | Eliminates redundant conditional branches and bounds checks proven statically true/false via `DominatorTree` edge predicates, exact constant-range/interval implication, transitive relational chains, `LoopInfo`, and `ScalarEvolution` (SCEV). |
| `optiguard-prof` | `Module` | `optiguard::HotPathProfilerPass` | Injects atomic-free `i64` basic-block execution counters after PHI nodes / landing pads and emits a module constructor + `atexit` hook calling `liboptiguard_rt.a` to print the top-10 hottest blocks (`table`, `json`, or `csv`). |

## Repository Layout

```text
optiguard-llvm/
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

## Benchmark Table (`perf stat`)

Measured in Ubuntu 24.04 (LLVM 18.1.3) via `python3 benchmarks/run_benchmarks.py --iters 20000` (`checksum=10731520000` verified identical across all configurations). Run on a bare-metal Linux host with `perf` installed to populate hardware counter columns:

| Configuration | Instructions | Branches | Branch Misses | Wall Time | Compile Time |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `-O2` | N/A | N/A | N/A | 10.79 ms | 99.9 ms |
| `-O3` | N/A | N/A | N/A | 10.48 ms | 70.2 ms |
| `-O2 + OptiGuard` | N/A | N/A | N/A | 10.87 ms | 73.9 ms |
