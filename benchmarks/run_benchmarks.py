#!/usr/bin/env python3
"""Benchmark runner comparing -O2, -O3, and -O2 + OptiGuard via Linux perf stat."""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def parse_perf_csv(stderr_text: str) -> dict[str, str]:
    metrics: dict[str, str] = {}
    for raw in stderr_text.splitlines():
        parts = [p.strip() for p in raw.split(",")]
        if len(parts) < 3:
            continue
        value, _unit, event = parts[0], parts[1], parts[2]
        if not event:
            continue
        key = event.split(":")[0]
        metrics[key] = value
    return metrics


def format_int(val: str) -> str:
    cleaned = val.replace(",", "").strip()
    if cleaned.isdigit():
        return f"{int(cleaned):,}"
    return val if val else "N/A"


def compile_variant(
    clang: str, src: Path, out_bin: Path, flags: list[str]
) -> float:
    cmd = [clang, *flags, str(src), "-o", str(out_bin)]
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    if proc.returncode != 0:
        raise RuntimeError(
            f"Compilation failed ({' '.join(cmd)}):\n{proc.stderr}"
        )
    return elapsed_ms


def run_soundness_check(clang: str, opt: str, plugin: Path, src: Path, workdir: Path) -> None:
    ll_path = workdir / "bench.ll"
    emit_cmd = [clang, "-O1", "-Xclang", "-disable-llvm-passes", "-emit-llvm", "-S", str(src), "-o", str(ll_path)]
    emit = subprocess.run(emit_cmd, capture_output=True, text=True, check=False)
    if emit.returncode != 0:
        raise RuntimeError(f"LLVM IR emission failed:\n{emit.stderr}")

    verify_cmd = [
        opt,
        f"-load-pass-plugin={plugin}",
        "-passes=optiguard-dce,verify",
        "-disable-output",
        str(ll_path),
    ]
    ver = subprocess.run(verify_cmd, capture_output=True, text=True, check=False)
    if ver.returncode != 0:
        raise RuntimeError(f"IR verifier check failed:\n{ver.stderr}")


def run_with_perf(
    perf_bin: str | None, binary: Path, run_args: list[str]
) -> tuple[str, dict[str, str], float]:
    if perf_bin is not None:
        cmd = [
            perf_bin,
            "stat",
            "-x,",
            "-e",
            "instructions,branches,branch-misses",
            str(binary),
            *run_args,
        ]
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        wall_ms = (time.perf_counter() - t0) * 1000.0
        if proc.returncode == 0:
            metrics = parse_perf_csv(proc.stderr)
            return proc.stdout.strip(), metrics, wall_ms
        # Fallback if perf is blocked by kernel permissions (e.g. container)
        print(
            f"[warn] perf stat unavailable for {binary.name} "
            f"(exit {proc.returncode}); falling back to wall-clock timing.",
            file=sys.stderr,
        )

    t0 = time.perf_counter()
    proc = subprocess.run(
        [str(binary), *run_args], capture_output=True, text=True, check=False
    )
    wall_ms = (time.perf_counter() - t0) * 1000.0
    if proc.returncode != 0:
        raise RuntimeError(f"Benchmark binary failed ({binary}):\n{proc.stderr}")
    return proc.stdout.strip(), {}, wall_ms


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
        "--source",
        type=Path,
        default=Path(__file__).resolve().parent / "array_bounds_bench.c",
        help="Benchmark C source file",
    )
    parser.add_argument("--clang", default="clang", help="clang executable")
    parser.add_argument("--opt", default="opt", help="opt executable")
    parser.add_argument("--n", default="4096", help="Array length argument")
    parser.add_argument("--iters", default="50000", help="Outer loop iterations")
    args = parser.parse_args()

    clang_bin = shutil.which(args.clang)
    if clang_bin is None:
        print(f"error: clang executable '{args.clang}' not found in PATH.", file=sys.stderr)
        return 1

    plugin_path = args.plugin.resolve()
    if not plugin_path.is_file():
        print(
            f"error: plugin not found at {plugin_path}. Build first with CMake/Ninja.",
            file=sys.stderr,
        )
        return 1

    opt_bin = shutil.which(args.opt)
    perf_bin = shutil.which("perf")
    if perf_bin is None:
        print(
            "[warn] Linux 'perf' not found; hardware counters will display as N/A.",
            file=sys.stderr,
        )

    variants = [
        ("-O2", ["-O2"]),
        ("-O3", ["-O3"]),
        ("-O2 + OptiGuard", ["-O2", f"-fpass-plugin={plugin_path}"]),
    ]

    run_args = [args.n, args.iters]
    rows: list[tuple[str, str, str, str, str, str]] = []
    baseline_output: str | None = None

    with tempfile.TemporaryDirectory(prefix="optiguard_bench_") as tmp:
        workdir = Path(tmp)

        if opt_bin is not None:
            run_soundness_check(clang_bin, opt_bin, plugin_path, args.source, workdir)

        for label, flags in variants:
            safe_name = label.lower().replace(" ", "_").replace("+", "plus").replace("-", "")
            out_bin = workdir / f"bench_{safe_name}"
            compile_ms = compile_variant(clang_bin, args.source, out_bin, flags)
            stdout, metrics, wall_ms = run_with_perf(perf_bin, out_bin, run_args)

            if baseline_output is None:
                baseline_output = stdout
            elif stdout != baseline_output:
                raise RuntimeError(
                    f"Output mismatch for {label}! Expected '{baseline_output}', got '{stdout}'"
                )

            rows.append(
                (
                    label,
                    format_int(metrics.get("instructions", "N/A")),
                    format_int(metrics.get("branches", "N/A")),
                    format_int(metrics.get("branch-misses", "N/A")),
                    f"{wall_ms:.2f} ms",
                    f"{compile_ms:.1f} ms",
                )
            )

    print(f"Verified identical program output: `{baseline_output}`\n")
    print("| Configuration | Instructions | Branches | Branch Misses | Wall Time | Compile Time |")
    print("| :--- | ---: | ---: | ---: | ---: | ---: |")
    for row in rows:
        print(f"| {row[0]} | {row[1]} | {row[2]} | {row[3]} | {row[4]} | {row[5]} |")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
