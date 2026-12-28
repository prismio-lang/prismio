#!/usr/bin/env python3
"""Whether two compilers emit the same programs: each built by both, compared byte for byte.

    python3 tools/pir_emit_compare.py --compiler <new>/bin/prismio --against <old>/bin/prismio
    python3 tools/pir_emit_compare.py --compiler <new> --against <old> --build-flag=--debug
    python3 tools/pir_emit_compare.py --compiler <new> --against <old> tests/pir_emit_calls.psm

For a change that must move nothing. Both compilers are packaged toolchains, each reading
its own library; the toolchain's path, which debug info and failure messages carry, is
read as one name. A program that differs is listed with the functions that do, each
compared with its value names, labels and metadata numbered in order of appearance, so
"names only" means the same instructions in the same order.

The default programs are the tests, the hosted benchmarks, the probes and the compiler.
"""
import argparse
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

from ir_snapshot import REPO

TOKEN = re.compile(r"%[\w.$-]+|%\"[^\"]*\"|![0-9]+")
LABEL = re.compile(r"^(\"[^\"]*\"|[\w.$-]+):")
ATTRIBUTES = re.compile(r"^attributes (#\d+) = (.*)$", re.M)


def corpus():
    paths = []
    for pattern in ("tests/*.psm", "benchmarks/hosted/prismio/*.psm", "docs/pir_impact/probes/*.psm"):
        paths += glob.glob(os.path.join(REPO, pattern))
    paths = [p for p in paths if not os.path.basename(p).startswith("neg_")]
    return sorted(paths) + [os.path.join(REPO, "src", "main.psm")]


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


def build(compiler, source, flags, out):
    """The IR `compiler` writes for `source`, with its own directory named TOOLCHAIN."""
    env = dict(os.environ, PRISMIO_INTERNAL_HOSTED="1")
    try:
        done = subprocess.run([compiler, "build", source, *flags, "-o", out], cwd=os.path.dirname(out),
                              env=env, capture_output=True, text=True, errors="replace", timeout=600)
    except subprocess.TimeoutExpired:
        return None, "timed out"
    if done.returncode != 0 or not os.path.exists(out):
        return None, done.stdout + done.stderr
    with open(out, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    os.remove(out)
    toolchain = os.path.dirname(os.path.dirname(compiler))
    text = text.replace(toolchain, "TOOLCHAIN")
    # A string holding the path says how long it is.
    text = re.sub(r'\[\d+ x i8\] c"TOOLCHAIN', '[N x i8] c"TOOLCHAIN', text)
    return re.sub(r"(@\.aifprof\.)[0-9a-f]+\.\d+", r"\1X", text), done.stdout


def one(source, args, scratch):
    work = tempfile.mkdtemp(dir=scratch)
    before, said_before = build(args.against, source, args.build_flag, os.path.join(work, "x.ll"))
    after, said_after = build(args.compiler, source, args.build_flag, os.path.join(work, "x.ll"))
    name = os.path.relpath(source, REPO)
    if before is None and after is None:
        return None
    if before is None or after is None:
        which = "only the new compiler" if before is None else "only the old compiler"
        return name, False, f"builds with {which}: {(said_before if before is None else said_after)[-400:]}"
    if before == after:
        return name, True, ""
    old, new = functions(before), functions(after)
    differ = [f"{f} ({len(old.get(f, []))} -> {len(new.get(f, []))} lines)"
              for f in sorted(set(old) | set(new)) if old.get(f) != new.get(f)]
    return name, False, ", ".join(differ[:6]) if differ else "names only, or outside any function"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--against", required=True)
    parser.add_argument("--jobs", type=int, default=6)
    parser.add_argument("--build-flag", action="append", default=[], help="passed to every build")
    parser.add_argument("programs", nargs="*")
    args = parser.parse_args()
    args.compiler = os.path.abspath(args.compiler)
    args.against = os.path.abspath(args.against)
    sources = [os.path.abspath(p) for p in args.programs] or corpus()
    with tempfile.TemporaryDirectory(prefix="pir-compare-") as scratch:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            results = [r for r in pool.map(lambda s: one(s, args, scratch), sources) if r]
    differ = [r for r in results if not r[1]]
    print(f"{len(results)} programs build, {len(differ)} differ")
    for name, _, what in differ:
        print(f"  {name}: {what}")
    return 1 if differ else 0


if __name__ == "__main__":
    sys.exit(main())
