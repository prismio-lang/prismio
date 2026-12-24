#!/usr/bin/env python3
"""TCP echo: Prismio against C++, Go and Tokio, one server thread each. See README.md."""

import argparse
import json
import os
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from run import HERE, ROOT, refresh_report

CONNECTIONS = [1, 100, 10_000]


def build(out, compiler):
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
        arms[name] = str(binary)

    hosted = dict(os.environ, PRISMIO_INTERNAL_HOSTED="1")
    attempt("prismio", [compiler, "build", str(HERE / "prismio/echo.psm"), "-o", str(out / "prismio")],
            out / "prismio", env=hosted)
    llvm = Path("/opt/homebrew/opt/llvm/bin/clang++")
    cxx = str(llvm) if llvm.exists() else "clang++"
    attempt("cpp", [cxx, "-O3", "-std=c++20", str(HERE / "cpp/echo.cpp"), "-o", str(out / "cpp")], out / "cpp")
    attempt("go", ["go", "build", "-o", str(out / "go"), "./echo"], out / "go", cwd=HERE / "go")
    attempt("tokio", ["cargo", "build", "--release", "--offline", "--bin", "echo",
                      "--target-dir", str(out / "cargo")], out / "cargo/release/echo", cwd=HERE / "rust")
    attempt("load", ["go", "build", "-o", str(out / "load"), "./load"], out / "load", cwd=HERE / "go")
    return arms, skipped


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def process_stats(pid):
    """Resident bytes and CPU seconds so far."""
    rss, cpu = subprocess.run(["ps", "-o", "rss=,time=", "-p", str(pid)],
                              capture_output=True, text=True, check=True).stdout.split()
    seconds = 0.0
    for part in cpu.split(":"):
        seconds = seconds * 60 + float(part)
    return int(rss) * 1024, seconds


def once(server, load, connections, seconds):
    port = free_port()
    child = subprocess.Popen([server, str(port)])
    try:
        for _ in range(200):
            try:
                socket.create_connection(("127.0.0.1", port), timeout=1).close()
                break
            except OSError:
                time.sleep(0.02)
        driver = subprocess.Popen([load, str(port), str(connections), str(seconds)], text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        fields = {}
        for line in driver.stdout:
            name, value = line.strip().split(": ", 1)
            fields[name] = float(value)
            if name == "measuring":
                _, began = process_stats(child.pid)
            elif name == "loaded":
                fields["rss"], ended = process_stats(child.pid)
                served = fields["requests_per_second"] * seconds
                fields["cpu_us"] = (ended - began) / served * 1e6
            else:
                continue
            driver.stdin.write("\n")
            driver.stdin.flush()
        if driver.wait() != 0:
            sys.exit(f"the load on {server} failed at {connections} connections")
        return fields
    finally:
        child.kill()
        child.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=str(ROOT / ".prismio/build/release/prismio"))
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--seconds", type=int, default=3)
    parser.add_argument("--output", default=str(HERE / "echo.json"))
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as directory:
        arms, skipped = build(Path(directory), str(Path(args.compiler).resolve()))
        load = arms.pop("load", None)
        if load is None:
            sys.exit(f"the load generator did not build: {skipped['load']}")
        for name, why in skipped.items():
            print(f"skipped {name}: {why}")
        average = os.getloadavg()
        report = {"runs": args.runs, "load": average, "skipped": skipped, "echo": {}}
        print(f"load average {average[0]:.1f}, {args.runs} runs of {args.seconds} s\n")
        print(f"{'connections':<13}{'arm':<10}{'requests/s':>12}{'p50 us':>10}{'p99 us':>10}{'peak MB':>10}{'CPU us/req':>12}")
        for connections in CONNECTIONS:
            # Interleaved, so that a change in the machine falls on every arm alike.
            samples = {name: [] for name in arms}
            for _ in range(args.runs):
                for name, server in arms.items():
                    samples[name].append(once(server, load, connections, args.seconds))
            for name in arms:
                r = {k: statistics.median(s[k] for s in samples[name])
                     for k in ("requests_per_second", "cpu_us", "p50_us", "p99_us", "rss")}
                report["echo"].setdefault(f"{connections:,}", {})[name] = r
                print(f"{connections:<13,}{name:<10}{r['requests_per_second']:>12,.0f}{r['p50_us']:>10.1f}"
                      f"{r['p99_us']:>10.1f}{r['rss'] / 1e6:>10.1f}{r['cpu_us']:>12.2f}")
    Path(args.output).write_text(json.dumps(report, indent=1) + "\n")
    if Path(args.output).resolve() == HERE / "echo.json":
        refresh_report()


if __name__ == "__main__":
    main()
