#!/usr/bin/env python3
"""What `--pir-emit` changes: every program built with and without it, compared per function.

    python3 tools/pir_emit_compare.py --compiler .prismio/build/release/prismio
    python3 tools/pir_emit_compare.py --compiler <c> tests/pir_emit_calls.psm --why
    python3 tools/pir_emit_compare.py --compiler <new> --against <old>
    python3 tools/pir_emit_compare.py --compiler <c> --build-flag=--debug

Each program is built to `-O3` IR twice and each function compared with its value names,
labels and metadata numbers renamed in order of appearance, so "0 differ" means the same
instructions in the same order. It reports how many functions were lowered, which programs
build in only one of the two, and the functions that differ. LLVM orders phis by how blocks
were built, so functions that match but for phi or operand order are only counted. Functions with the same
instructions in another order, as when a literal's fields are computed before it is
allocated, are counted apart and named with `--moved`. `--why` adds why the others
were refused, most frequent first. `--raw` compares the IR before optimisation.

A refused function is emitted by the statements' walk and so compares equal: **read the
lowered count before the differences.** `--min-lowered N` fails when fewer were lowered.

`--against <old>` compares two compilers instead, each with and without the flag, on the IR
bytes: for a change that must move nothing. The old compiler is run from the new one's
directory, since the library's path is in the IR.

Programs run outside the checkout, so `std.*` is the compiler's own packaged library.
"""
import argparse
import collections
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

from ir_snapshot import REPO, under_neutral_name

COUNT = re.compile(r"^pir emit: (\d+) function", re.M)
REFUSED = re.compile(r"^pir refused: .*?: (.*)$", re.M)
TOKEN = re.compile(r"%[\w.$-]+|%\"[^\"]*\"|![0-9]+")
LABEL = re.compile(r"^(\"[^\"]*\"|[\w.$-]+):")
ATTRIBUTES = re.compile(r"^attributes (#\d+) = (.*)$", re.M)


def corpus():
    paths = []
    for pattern in ("tests/*.psm", "benchmarks/hosted/prismio/*.psm", "docs/pir_impact/probes/*.psm"):
        paths += glob.glob(os.path.join(REPO, pattern))
    return sorted(p for p in paths if not os.path.basename(p).startswith("neg_"))


def functions(text):
    """Each function's body with names, labels and metadata numbered in order of appearance."""
    attributes = dict(ATTRIBUTES.findall(text))
    found = {}
    for match in re.finditer(r"^define [^\n]*?@([\w.$]+|\"[^\"]+\")\(.*?^}", text, re.M | re.S):
        names = {}

        def rename(token):
            return names.setdefault(token, f"{token[0]}{len(names)}")

        lines = []
        for line in match.group(0).split("\n"):
            line = line.split("; preds")[0].rstrip()
            line = re.sub(r"#\d+", lambda m: attributes.get(m.group(0), m.group(0)), line)
            label = LABEL.match(line)
            if label:
                lines.append(rename("%" + label.group(1)) + ":")
                continue
            lines.append(TOKEN.sub(lambda m: rename(m.group(0)), line))
        found[match.group(1)] = lines
    return found


def shape(lines):
    """The instructions without their names, each run of phis in one order."""
    out, phis = [], []
    for line in lines:
        line = TOKEN.sub(lambda m: m.group(0)[0], line)
        if " = phi " in line:
            kind, incoming = line.split(" [", 1)
            phis.append(kind + " [" + ", ".join(sorted(re.findall(r"\[[^\]]*\]", " [" + incoming))))
            continue
        out += sorted(phis) + [line]
        phis = []
    return out + sorted(phis)


def build(compiler, source, flags, out):
    env = dict(os.environ, PRISMIO_INTERNAL_HOSTED="1")
    try:
        done = subprocess.run([compiler, "build", source, *flags, "-o", out], cwd=os.path.dirname(out),
                              env=env, capture_output=True, text=True, errors="replace", timeout=300)
    except subprocess.TimeoutExpired:
        return None, "timed out"
    if done.returncode != 0 or not os.path.exists(out):
        return None, done.stdout + done.stderr
    with open(out, encoding="utf-8", errors="replace") as handle:
        return handle.read(), done.stdout


def walk_flags(compiler):
    """What makes `compiler` emit every function by the statements' walk."""
    said = subprocess.run([compiler, "build", "--help-all"], capture_output=True, text=True).stdout
    return ["--no-pir-emit"] if "--no-pir-emit" in said else []


def one(source, args, scratch):
    work = tempfile.mkdtemp(dir=scratch)
    level = args.build_flag + ([] if args.raw or args.against else ["-O3"])
    result = {"source": os.path.relpath(source, REPO), "lowered": 0, "why": [], "differ": [], "renamed": 0, "moved": [], "broken": ""}
    if args.against:
        for emit in (False, True):
            flag = level + (["--pir-emit"] if emit else [])
            texts = []
            for compiler in (args.against, args.compiler):
                mode = flag if emit else level + walk_flags(compiler)
                text, said = build(compiler, source, mode, os.path.join(work, "x.ll"))
                texts.append(text)
                count = COUNT.search(said) if text else None
                result["lowered"] = int(count.group(1)) if count else result["lowered"]
            if texts[0] != texts[1]:
                result["differ"].append("IR " + (" ".join(flag) or "without the flag"))
        return result
    walked, _ = build(args.compiler, source, level + walk_flags(args.compiler), os.path.join(work, "walk.ll"))
    lowered, said = build(args.compiler, source, [*level, "--pir-emit", "--pir-coverage"],
                          os.path.join(work, "pir.ll"))
    if (walked is None) != (lowered is None):
        result["broken"] = said[-600:] if lowered is None else "builds only with --pir-emit"
        return result
    if walked is None:
        return None
    result["lowered"] = int(COUNT.search(said).group(1))
    result["why"] = REFUSED.findall(said)
    before, after = functions(walked), functions(lowered)
    for name in sorted(set(before) | set(after)):
        if before.get(name) != after.get(name):
            if name in before and name in after and shape(before[name]) == shape(after[name]):
                result["renamed"] += 1
                continue
            if name in before and name in after and sorted(shape(before[name])) == sorted(shape(after[name])):
                result["moved"].append(name)
                continue
            sizes = (len(before.get(name, [])), len(after.get(name, [])))
            result["differ"].append(f"{name} ({sizes[0]} -> {sizes[1]} lines)")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--against")
    parser.add_argument("--raw", action="store_true")
    parser.add_argument("--why", action="store_true")
    parser.add_argument("--moved", action="store_true")
    parser.add_argument("--min-lowered", type=int, default=0)
    parser.add_argument("--jobs", type=int, default=6)
    parser.add_argument("--build-flag", action="append", default=[], help="passed to every build")
    parser.add_argument("programs", nargs="*")
    args = parser.parse_args()
    args.compiler, copy = under_neutral_name(args.compiler)
    copies = [copy]
    if args.against:
        beside = os.path.join(os.path.dirname(args.compiler), f"against-{os.getpid()}")
        shutil.copy2(args.against, beside)
        args.against = beside
        copies.append(beside)
    sources = [os.path.abspath(p) for p in args.programs] or corpus()
    try:
        with tempfile.TemporaryDirectory(prefix="pir-compare-") as scratch:
            with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
                results = [r for r in pool.map(lambda s: one(s, args, scratch), sources) if r]
    finally:
        for copy in filter(None, copies):
            os.remove(copy)

    lowered = sum(r["lowered"] for r in results)
    broken = [r for r in results if r["broken"]]
    differ = [r for r in results if r["differ"]]
    print(f"{len(results)} programs build, {lowered} functions lowered, "
          f"{len(differ)} programs differ, {len(broken)} build one way only")
    renamed = sum(r["renamed"] for r in results)
    if renamed:
        print(f"{renamed} more functions have the same instructions with phis or operands in another order")
    moved = [(r["source"], name) for r in results for name in r["moved"]]
    if moved:
        print(f"{len(moved)} more functions have the same instructions in another order")
    if args.moved:
        for source, name in moved:
            print(f"  moved {source}: {name}")
    for r in broken:
        print(f"  BROKEN {r['source']}: {r['broken']}")
    for r in differ:
        print(f"  {r['source']}: {', '.join(r['differ'][:6])}")
    if args.why:
        for why, count in collections.Counter(w for r in results for w in r["why"]).most_common(60):
            print(f"  {count:>7}  {why}")
    if lowered < args.min_lowered:
        print(f"only {lowered} functions lowered; expected at least {args.min_lowered}")
        return 1
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())
