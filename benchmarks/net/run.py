#!/usr/bin/env python3
"""Task costs, Prismio against C++, Go and Tokio. See README.md."""

import argparse
import importlib.util
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent

SPAWN = [10_000, 100_000, 1_000_000]
SWITCH = [(1, 1_000_000), (100, 10_000), (10_000, 100)]
AWAIT = 1_000_000
HOLD = [100_000, 200_000, 400_000]
HOLD_MILLIS = 1000


def build(out, compiler):
    """The arms that can be built here, and why each other one cannot."""
    arms, skipped = {}, {}

    def attempt(name, command, binary, cwd=None, env=None):
        if shutil.which(command[0]) is None:
            skipped[name] = f"{command[0]} is not installed"
            return
        done = subprocess.run(command, cwd=cwd, env=env, capture_output=True, text=True)
        if done.returncode != 0:
            tail = (done.stderr or done.stdout).strip().splitlines()
            errors = [line for line in tail if line.startswith("error")]
            skipped[name] = (errors or tail or ["the build failed"])[0]
            return
        arms[name] = [str(binary)]

    hosted = dict(os.environ, PRISMIO_INTERNAL_HOSTED="1")
    attempt("prismio", [compiler, "build", str(HERE / "prismio/tasks.psm"), "-o", str(out / "prismio")],
            out / "prismio", env=hosted)
    llvm = Path("/opt/homebrew/opt/llvm/bin/clang++")
    cxx = str(llvm) if llvm.exists() else "clang++"
    attempt("cpp", [cxx, "-O3", "-std=c++20", "-pthread", str(HERE / "cpp/tasks.cpp"), "-o", str(out / "cpp")],
            out / "cpp")
    attempt("go", ["go", "build", "-o", str(out / "go"), "."], out / "go", cwd=HERE / "go")
    # --offline: a benchmark run never downloads crates.
    attempt("tokio", ["cargo", "build", "--release", "--offline", "--target-dir", str(out / "cargo")],
            out / "cargo/release/tasks", cwd=HERE / "rust")
    return arms, skipped


def once(command):
    """One run: what the program reported, plus its CPU time and peak memory."""
    with tempfile.TemporaryFile(mode="w+") as out:
        child = subprocess.Popen(command, stdout=out)
        _, status, usage = os.wait4(child.pid, 0)
        child.returncode = os.waitstatus_to_exitcode(status)
        if child.returncode != 0:
            sys.exit(f"{' '.join(command)} exited with {child.returncode}")
        out.seek(0)
        fields = dict(line.split(": ", 1) for line in out.read().splitlines() if ": " in line)
    # ru_maxrss is bytes on macOS and KiB on Linux.
    scale = 1 if platform.system() == "Darwin" else 1024
    return {
        "count": int(fields["count"]),
        "elapsed_ns": int(fields["elapsed_ns"]),
        "cpu_ns": int((usage.ru_utime + usage.ru_stime) * 1e9),
        "rss": usage.ru_maxrss * scale,
    }


def measure(command, runs):
    samples = [once(command) for _ in range(runs)]
    count = samples[0]["count"]
    wall = sorted(s["elapsed_ns"] / count for s in samples)
    return {
        "ns": statistics.median(wall),
        "low": wall[0],
        "high": wall[-1],
        "cpu_ns": statistics.median(s["cpu_ns"] / count for s in samples),
        "rss": statistics.median(s["rss"] for s in samples),
    }


def slope(points):
    """Least squares: bytes of peak memory per extra task."""
    xs, ys = [p[0] for p in points], [p[1] for p in points]
    mx, my = statistics.fmean(xs), statistics.fmean(ys)
    return sum((x - mx) * (y - my) for x, y in points) / sum((x - mx) ** 2 for x in xs)


def refresh_report():
    """Rewrites the main suite's report.html from its last results, with these in it."""
    spec = importlib.util.spec_from_file_location("bench_run", HERE.parent / "run.py")
    bench = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bench)
    results = HERE.parent / "results/results.json"
    if results.is_file():
        bench.write_html_report(json.loads(results.read_text()), results.parent / "report.html", results.name)
        print(f"report: {results.parent / 'report.html'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=str(ROOT / ".prismio/build/release/prismio"))
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--output", default=str(HERE / "results.json"))
    args = parser.parse_args()

    rows = [(f"spawn {n:,}", ["spawn", str(n)]) for n in SPAWN]
    rows += [(f"switch {t:,} tasks", ["switch", str(t), str(r)]) for t, r in SWITCH]
    rows += [("await a child", ["await", str(AWAIT)])]

    with tempfile.TemporaryDirectory() as directory:
        arms, skipped = build(Path(directory), str(Path(args.compiler).resolve()))
        for name, why in skipped.items():
            print(f"skipped {name}: {why}")
        load = os.getloadavg()
        report = {"runs": args.runs, "load": load, "skipped": skipped, "time": {}, "memory": {}}
        print(f"load average {load[0]:.1f}, {os.cpu_count()} processors, {args.runs} runs\n")
        print(f"{'workload':<22}{'arm':<10}{'ns/op':>9}{'range':>18}{'CPU ns/op':>12}")
        for label, arguments in rows:
            for name, command in arms.items():
                r = measure(command + arguments, args.runs)
                report["time"].setdefault(label, {})[name] = r
                spread = f"{r['low']:.1f}-{r['high']:.1f}"
                print(f"{label:<22}{name:<10}{r['ns']:>9.1f}{spread:>18}{r['cpu_ns']:>12.1f}")
        print(f"\n{'arm':<10}{'bytes/task':>11}   peak MB at " + ", ".join(f"{n:,}" for n in HOLD))
        for name, command in arms.items():
            points = [(n, measure(command + ["hold", str(n), str(HOLD_MILLIS)], 3)["rss"]) for n in HOLD]
            per = slope(points)
            report["memory"][name] = {"bytes_per_task": per, "points": points}
            print(f"{name:<10}{per:>11.0f}   " + ", ".join(f"{rss / 1e6:.1f}" for _, rss in points))
    Path(args.output).write_text(json.dumps(report, indent=1) + "\n")
    if Path(args.output).resolve() == HERE / "results.json":
        refresh_report()


if __name__ == "__main__":
    main()
