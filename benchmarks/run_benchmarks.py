#!/usr/bin/env python3
"""Benchmark runner for OptiGuard.

Reports:
  1. Redundant guard elimination impact: `mem2reg` vs `mem2reg,optiguard-dce`
     (and `mem2reg,simplifycfg` vs `mem2reg,optiguard-dce,simplifycfg`) with:
       - Static LLVM IR counts (instructions, icmp, conditional br, basic blocks)
       - Dynamic basic-block & conditional-branch execution counts collected by
         OptiGuard's own `optiguard-prof` runtime (`OPTIGUARD_FORMAT=json`)
       - Median wall time (>500 ms target) and compile/pass time
  2. Production pipeline comparison: `-O2` vs `-O2 + OptiGuard` vs `-O3`
     using a >500 ms workload with median compile time and wall time to verify
     identical checksums and near-zero overhead (<1% target).
  3. Optional Linux `perf stat` hardware counters when available.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path


@dataclass
class IRStats:
    basic_blocks: int
    instructions: int
    icmp_count: int
    cond_branches: int
    uncond_branches: int


_LABEL_RE = re.compile(r"^([A-Za-z0-9_.$][A-Za-z0-9_.$+-]*):")
_ICMP_RE = re.compile(r"\bicmp\b")
_COND_BR_RE = re.compile(r"^\s*br\s+i1\b")
_UNCOND_BR_RE = re.compile(r"^\s*br\s+label\b")
_DEFINE_RE = re.compile(r"^define\s+.*@([A-Za-z0-9_.$]+)\s*\(")


def analyze_ir(ll_path: Path) -> tuple[IRStats, set[tuple[str, str]]]:
    """Return static IR counts and the set of (func, block_label) ending in `br i1`."""
    in_fn = False
    fn_name = ""
    prev_was_define = False
    bb_idx = 0
    cur_label = ""
    cur_has_cond_br = False

    basic_blocks = 0
    instructions = 0
    icmp_count = 0
    cond_branches = 0
    uncond_branches = 0
    cond_blocks: set[tuple[str, str]] = set()

    def flush_block() -> None:
        nonlocal cur_has_cond_br
        if cur_has_cond_br and fn_name:
            cond_blocks.add((fn_name, cur_label))
        cur_has_cond_br = False

    for raw in ll_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith(";"):
            continue
        if line.startswith("define "):
            m = _DEFINE_RE.match(line)
            fn_name = m.group(1) if m else ""
            in_fn = True
            prev_was_define = line.endswith("{")
            bb_idx = 0
            cur_label = ""
            cur_has_cond_br = False
            continue
        if not in_fn:
            continue
        if line == "}":
            flush_block()
            in_fn = False
            prev_was_define = False
            continue
        lm = _LABEL_RE.match(line)
        if lm:
            flush_block()
            # HotPathProfiler labels unnamed numeric IR blocks sequentially as bb<idx>.
            cur_label = f"bb{bb_idx}" if lm.group(1).isdigit() else lm.group(1)
            basic_blocks += 1
            bb_idx += 1
            prev_was_define = False
            continue
        if prev_was_define:
            cur_label = f"bb{bb_idx}"
            basic_blocks += 1
            bb_idx += 1
            prev_was_define = False
        instructions += 1
        if _ICMP_RE.search(line):
            icmp_count += 1
        if _COND_BR_RE.match(line):
            cond_branches += 1
            cur_has_cond_br = True
        elif _UNCOND_BR_RE.match(line):
            uncond_branches += 1

    return (
        IRStats(
            basic_blocks=basic_blocks,
            instructions=instructions,
            icmp_count=icmp_count,
            cond_branches=cond_branches,
            uncond_branches=uncond_branches,
        ),
        cond_blocks,
    )


def run_cmd(
    cmd: list[str], env: dict[str, str] | None = None
) -> tuple[subprocess.CompletedProcess[str], float]:
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False, env=env)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed ({' '.join(cmd)}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc, elapsed_ms


def measure_wall_time(binary: Path, run_args: list[str], runs: int) -> tuple[str, float]:
    timings: list[float] = []
    output: str | None = None
    for _ in range(runs):
        proc, wall_ms = run_cmd([str(binary), *run_args])
        out = proc.stdout.strip()
        if output is None:
            output = out
        elif out != output:
            raise RuntimeError(f"Non-deterministic output from {binary}: {output!r} vs {out!r}")
        timings.append(wall_ms)
    return output or "", statistics.median(timings)


def measure_compile_time(cmd: list[str], runs: int) -> float:
    timings: list[float] = []
    for _ in range(runs):
        _, elapsed_ms = run_cmd(cmd)
        timings.append(elapsed_ms)
    return statistics.median(timings)


def parse_perf_csv(stderr_text: str) -> dict[str, str]:
    metrics: dict[str, str] = {}
    for raw in stderr_text.splitlines():
        parts = [p.strip() for p in raw.split(",")]
        if len(parts) < 3 or not parts[2]:
            continue
        metrics[parts[2].split(":")[0]] = parts[0]
    return metrics


def probe_perf(perf_bin: str | None, binary: Path, run_args: list[str]) -> dict[str, str] | None:
    if perf_bin is None:
        return None
    proc = subprocess.run(
        [perf_bin, "stat", "-x,", "-e", "instructions,branches,branch-misses", str(binary), *run_args],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return None
    metrics = parse_perf_csv(proc.stderr)
    return metrics if metrics else None


def fmt_int(n: int) -> str:
    return f"{n:,}"


def fmt_delta_pct(base: float, val: float) -> str:
    if base == 0:
        return "0.00%"
    pct = ((val - base) / base) * 100.0
    sign = "+" if pct >= 0 else ""
    return f"{sign}{pct:.2f}%"


def profile_ir(
    opt_bin: str,
    clang_bin: str,
    plugin_path: Path,
    runtime_path: Path,
    in_ll: Path,
    workdir: Path,
    tag: str,
    run_args: list[str],
    opt_flag: str = "-O0",
) -> tuple[str, int, int]:
    """Instrument `in_ll` with optiguard-prof and return (stdout, total_bb_execs, cond_br_execs)."""
    _, cond_blocks = analyze_ir(in_ll)
    prof_ll = workdir / f"{tag}_prof.ll"
    prof_bin = workdir / f"{tag}_prof"
    prof_json = workdir / f"{tag}_prof.json"

    run_cmd([
        opt_bin,
        f"-load-pass-plugin={plugin_path}",
        "-passes=optiguard-prof,verify",
        "-S",
        str(in_ll),
        "-o",
        str(prof_ll),
    ])
    run_cmd([clang_bin, opt_flag, str(prof_ll), str(runtime_path), "-o", str(prof_bin)])

    env = dict(os.environ)
    env["OPTIGUARD_FORMAT"] = "json"
    env["OPTIGUARD_OUTPUT"] = str(prof_json)
    proc, _ = run_cmd([str(prof_bin), *run_args], env=env)

    entries = json.loads(prof_json.read_text(encoding="utf-8"))
    total_execs = sum(int(e["count"]) for e in entries)
    cond_execs = sum(
        int(e["count"])
        for e in entries
        if (e["function"], e["block"]) in cond_blocks
    )
    return proc.stdout.strip(), total_execs, cond_execs


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--plugin",
        type=Path,
        default=repo_root / "build" / "libOptiGuard.so",
        help="Path to libOptiGuard.so",
    )
    parser.add_argument(
        "--runtime",
        type=Path,
        default=repo_root / "build" / "liboptiguard_rt.a",
        help="Path to liboptiguard_rt.a",
    )
    parser.add_argument(
        "--source",
        type=Path,
        default=Path(__file__).resolve().parent / "array_bounds_bench.c",
        help="Benchmark C source file",
    )
    parser.add_argument("--clang", default="clang", help="clang executable")
    parser.add_argument("--opt", default="opt", help="opt executable")
    parser.add_argument("--n", default="4096", help="Array length argument")
    parser.add_argument(
        "--iters",
        default="1500000",
        help="Outer loop iterations for -O2/-O3 wall-time benchmark (>500 ms)",
    )
    parser.add_argument(
        "--stage1-iters",
        default="120000",
        help="Outer loop iterations for mem2reg vs optiguard-dce wall-time (>500 ms)",
    )
    parser.add_argument(
        "--prof-iters",
        default="5000",
        help="Outer loop iterations for optiguard-prof dynamic counts",
    )
    parser.add_argument(
        "--runs",
        type=int,
        default=3,
        help="Timed runs per configuration (median reported)",
    )
    parser.add_argument(
        "--compile-runs",
        type=int,
        default=5,
        help="Repeated compile runs for median compile time",
    )
    args = parser.parse_args()

    clang_bin = shutil.which(args.clang)
    opt_bin = shutil.which(args.opt)
    if clang_bin is None or opt_bin is None:
        print("error: clang and opt must be available in PATH.", file=sys.stderr)
        return 1

    plugin_path = args.plugin.resolve()
    runtime_path = args.runtime.resolve()
    if not plugin_path.is_file() or not runtime_path.is_file():
        print(f"error: build artifacts missing ({plugin_path}, {runtime_path})", file=sys.stderr)
        return 1

    prod_args = [args.n, args.iters]
    stage1_args = [args.n, args.stage1_iters]
    prof_args = [args.n, args.prof_iters]
    perf_bin = shutil.which("perf")

    with tempfile.TemporaryDirectory(prefix="optiguard_bench_") as tmp:
        workdir = Path(tmp)

        # ------------------------------------------------------------------
        # Stage 1: Redundant guard elimination (mem2reg vs mem2reg,optiguard-dce)
        # ------------------------------------------------------------------
        raw_ll = workdir / "raw.ll"
        run_cmd([
            clang_bin, "-O1", "-Xclang", "-disable-llvm-passes",
            "-emit-llvm", "-S", str(args.source), "-o", str(raw_ll),
        ])

        stage1_specs = [
            ("`mem2reg`", ["-passes=mem2reg,verify"]),
            ("`mem2reg,optiguard-dce`", [f"-load-pass-plugin={plugin_path}", "-passes=mem2reg,optiguard-dce,verify"]),
            ("`mem2reg,simplifycfg`", ["-passes=mem2reg,simplifycfg,verify"]),
            ("`mem2reg,optiguard-dce,simplifycfg`", [f"-load-pass-plugin={plugin_path}", "-passes=mem2reg,optiguard-dce,simplifycfg,verify"]),
        ]

        s1_results = []
        s1_baseline_out: str | None = None
        prof_baseline_out: str | None = None
        for idx, (label, opt_flags) in enumerate(stage1_specs):
            ir_out = workdir / f"s1_{idx}.ll"
            bin_out = workdir / f"s1_{idx}"
            pass_ms = measure_compile_time(
                [opt_bin, *opt_flags, "-S", str(raw_ll), "-o", str(ir_out)],
                runs=min(args.compile_runs, 3),
            )
            stats, _ = analyze_ir(ir_out)
            run_cmd([clang_bin, "-O0", str(ir_out), "-o", str(bin_out)])
            out_txt, wall_ms = measure_wall_time(bin_out, stage1_args, args.runs)

            if s1_baseline_out is None:
                s1_baseline_out = out_txt
            elif out_txt != s1_baseline_out:
                raise RuntimeError(f"Stage 1 checksum mismatch for {label}: {s1_baseline_out!r} vs {out_txt!r}")

            p_out, tot_bb, cond_br = profile_ir(
                opt_bin, clang_bin, plugin_path, runtime_path,
                ir_out, workdir, f"s1_{idx}", prof_args, opt_flag="-O0",
            )
            if prof_baseline_out is None:
                prof_baseline_out = p_out
            elif p_out != prof_baseline_out:
                raise RuntimeError(
                    f"Profiled Stage 1 checksum mismatch for {label}: {prof_baseline_out!r} vs {p_out!r}"
                )
            s1_results.append((label, stats, tot_bb, cond_br, wall_ms, pass_ms))

        # ------------------------------------------------------------------
        # Stage 2: Production pipeline (-O2 vs -O2 + OptiGuard vs -O3)
        # ------------------------------------------------------------------
        prod_specs = [
            ("-O2", ["-O2"]),
            ("-O2 + OptiGuard", ["-O2", f"-fpass-plugin={plugin_path}"]),
            ("-O3", ["-O3"]),
        ]
        prod_rows: list[tuple[str, IRStats, float, float, dict[str, str] | None]] = []
        prod_baseline_out: str | None = None

        for label, flags in prod_specs:
            slug = label.lower().replace(" ", "_").replace("+", "plus").replace("-", "")
            ll_out = workdir / f"prod_{slug}.ll"
            bin_out = workdir / f"prod_{slug}"

            run_cmd([clang_bin, *flags, "-emit-llvm", "-S", str(args.source), "-o", str(ll_out)])
            ir_st, _ = analyze_ir(ll_out)

            # Warm up once, then take median compile time
            run_cmd([clang_bin, *flags, str(args.source), "-o", str(bin_out)])
            cc_ms = measure_compile_time(
                [clang_bin, *flags, str(args.source), "-o", str(bin_out)],
                runs=args.compile_runs,
            )
            out_txt, wall_ms = measure_wall_time(bin_out, prod_args, args.runs)

            if prod_baseline_out is None:
                prod_baseline_out = out_txt
            elif out_txt != prod_baseline_out:
                raise RuntimeError(f"Stage 2 checksum mismatch for {label}: {prod_baseline_out!r} vs {out_txt!r}")

            prod_rows.append((label, ir_st, wall_ms, cc_ms, probe_perf(perf_bin, bin_out, prod_args)))

        # ------------------------------------------------------------------
        # Output Markdown Summary
        # ------------------------------------------------------------------
        print(f"Verified Stage 1 checksum (`n={args.n}, iters={args.stage1_iters}`): `{s1_baseline_out}`")
        print(f"Verified Stage 2 checksum (`n={args.n}, iters={args.iters}`): `{prod_baseline_out}`\n")

        print(f"### Table 1: Redundant Guard Elimination (`mem2reg` baseline, dynamic counts at `n={args.n}, iters={args.prof_iters}`)\n")
        print("| Pipeline | Static Instrs | Static `icmp` | Static `br i1` | Basic Blocks | Dynamic BB Execs | Dynamic Cond-Br Execs | Wall Time (`-O0` codegen) | Pass Time |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        base_s1 = s1_results[0]
        base_scfg = s1_results[2]
        for idx, (label, st, tot_bb, cond_br, wall_ms, pass_ms) in enumerate(s1_results):
            if idx == 1:
                ref = base_s1
                print(
                    f"| {label} | {fmt_int(st.instructions)} ({fmt_delta_pct(ref[1].instructions, st.instructions)}) | "
                    f"{fmt_int(st.icmp_count)} ({fmt_delta_pct(ref[1].icmp_count, st.icmp_count)}) | "
                    f"{fmt_int(st.cond_branches)} ({fmt_delta_pct(ref[1].cond_branches, st.cond_branches)}) | "
                    f"{fmt_int(st.basic_blocks)} ({fmt_delta_pct(ref[1].basic_blocks, st.basic_blocks)}) | "
                    f"{fmt_int(tot_bb)} ({fmt_delta_pct(ref[2], tot_bb)}) | "
                    f"{fmt_int(cond_br)} ({fmt_delta_pct(ref[3], cond_br)}) | "
                    f"{wall_ms:.2f} ms ({fmt_delta_pct(ref[4], wall_ms)}) | {pass_ms:.1f} ms |"
                )
            elif idx == 3:
                ref = base_scfg
                print(
                    f"| {label} | {fmt_int(st.instructions)} ({fmt_delta_pct(ref[1].instructions, st.instructions)}) | "
                    f"{fmt_int(st.icmp_count)} ({fmt_delta_pct(ref[1].icmp_count, st.icmp_count)}) | "
                    f"{fmt_int(st.cond_branches)} ({fmt_delta_pct(ref[1].cond_branches, st.cond_branches)}) | "
                    f"{fmt_int(st.basic_blocks)} ({fmt_delta_pct(ref[1].basic_blocks, st.basic_blocks)}) | "
                    f"{fmt_int(tot_bb)} ({fmt_delta_pct(ref[2], tot_bb)}) | "
                    f"{fmt_int(cond_br)} ({fmt_delta_pct(ref[3], cond_br)}) | "
                    f"{wall_ms:.2f} ms ({fmt_delta_pct(ref[4], wall_ms)}) | {pass_ms:.1f} ms |"
                )
            else:
                print(
                    f"| {label} | {fmt_int(st.instructions)} | {fmt_int(st.icmp_count)} | "
                    f"{fmt_int(st.cond_branches)} | {fmt_int(st.basic_blocks)} | "
                    f"{fmt_int(tot_bb)} | {fmt_int(cond_br)} | {wall_ms:.2f} ms | {pass_ms:.1f} ms |"
                )

        print(f"\n### Table 2: Production Pipeline (`-O2` vs `-O2 + OptiGuard` vs `-O3`, median of {args.runs} runtime / {args.compile_runs} compile runs)\n")
        base_wall = prod_rows[0][2]
        base_cc = prod_rows[0][3]
        print("| Configuration | Static Instrs | Static `icmp` | Static `br i1` | Wall Time | vs `-O2` | Compile Time | vs `-O2` |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for label, ir_st, wall_ms, cc_ms, _ in prod_rows:
            print(
                f"| `{label}` | {fmt_int(ir_st.instructions)} | {fmt_int(ir_st.icmp_count)} | "
                f"{fmt_int(ir_st.cond_branches)} | {wall_ms:.2f} ms | {fmt_delta_pct(base_wall, wall_ms)} | "
                f"{cc_ms:.1f} ms | {fmt_delta_pct(base_cc, cc_ms)} |"
            )

        if any(r[4] is not None for r in prod_rows):
            print("\n### Bonus: Linux `perf stat` Hardware Counters\n")
            print("| Configuration | Instructions | Branches | Branch Misses |")
            print("| :--- | ---: | ---: | ---: |")
            for label, _, _, _, pm in prod_rows:
                if pm:
                    print(
                        f"| `{label}` | {pm.get('instructions', '-')} | "
                        f"{pm.get('branches', '-')} | {pm.get('branch-misses', '-')} |"
                    )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
