#!/usr/bin/env python3
"""PIR impact audit: the --verify leak ledger over tests/ and the PIR probes.

Builds every program with `--verify`, runs it, and records what its ledger says.
The numbers feed docs/spec/PIR.md §20.4–20.5. Run from the compiler checkout:

    python3 docs/pir_impact/audit.py --compiler .prismio/build/release/prismio --out <file>.json

Builds happen in a scratch directory outside the checkout, so std comes from the
compiler's stdlib/ and not from source (prismio-out-of-tree-build-cwd).
"""
import argparse, concurrent.futures as cf, json, os, re, subprocess, sys, tempfile, pathlib

PLACE = re.compile(r"(\S+\.psm):(\d+) in ")


def unlisted(compiler, src, work, env, said):
    """How many leaked blocks have no source line of theirs in the compiler's own list
    (`--pir-coverage`), the places of those, and the lines it lists that did not leak here."""
    b = subprocess.run([compiler, "build", str(src), "--pir-coverage", "-o", str(work / "c.ll")],
                       cwd=work, env=env, capture_output=True, text=True, timeout=120)
    listed = set(re.findall(r"^    LEAK (\S+\.psm):(\d+): ", b.stdout, re.M))
    met, blocks, places = set(), 0, []
    for line in re.findall(r"^aif-leak: .*", said, re.M):
        at = set(PLACE.findall(line))
        met |= at & listed
        if not at & listed:
            blocks += int(line.split()[1])
            places.append(line)
    return blocks, places, sorted(":".join(x) for x in listed - met)


LEDGER = re.compile(r"aif-verify: (\d+) allocated, (\d+) released, (\d+) leaked, (\d+) violation")


def one(compiler, src, scratch, flags, listing=False):
    name = src.stem
    work = pathlib.Path(tempfile.mkdtemp(prefix=name + "-", dir=scratch))
    exe = work / name
    env = dict(os.environ, PRISMIO_INTERNAL_HOSTED="1")
    rec = {"program": str(src), "status": None}
    try:
        b = subprocess.run([compiler, "build", str(src), "--verify", *flags, "-o", str(exe)],
                           cwd=work, env=env, capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        rec["status"] = "build-timeout"
        return rec
    if b.returncode != 0 or not exe.exists():
        rec["status"] = "no-build"
        return rec
    try:
        r = subprocess.run([str(exe)], cwd=work, capture_output=True, text=True, timeout=10)
    except subprocess.TimeoutExpired:
        rec["status"] = "run-timeout"
        return rec
    m = LEDGER.search(r.stdout + r.stderr)
    if not m:
        rec["status"] = "no-ledger"
        return rec
    a, rel, leak, viol = map(int, m.groups())
    rec.update(status="ledger", allocated=a, released=rel, leaked=leak, violations=viol,
               exit=r.returncode)
    if listing:
        blocks, places, quiet = unlisted(compiler, src, work, env, r.stdout + r.stderr)
        rec.update(unlisted=blocks, unlisted_places=places, listed_only=quiet)
    return rec


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--only", nargs="*", help="programs to run instead of tests/ + probes")
    ap.add_argument("--build-flag", action="append", default=[],
                    help="passed to every `build`, e.g. --build-flag=--pir=off")
    ap.add_argument("--listed", action="store_true",
                    help="also compare each run with the leaks the compiler lists (pir.leaks)")
    args = ap.parse_args()
    root = pathlib.Path.cwd()
    compiler = str(pathlib.Path(args.compiler).resolve())
    if args.only:
        srcs = [pathlib.Path(p).resolve() for p in args.only]
    else:
        srcs = sorted((root / "tests").glob("*.psm")) + sorted((root / "docs/pir_impact/probes").glob("*.psm"))
    scratch = tempfile.mkdtemp(prefix="pir-impact-")
    with cf.ThreadPoolExecutor(args.jobs) as ex:
        recs = list(ex.map(lambda s: one(compiler, s, scratch, args.build_flag, args.listed), srcs))
    led = [r for r in recs if r["status"] == "ledger"]
    leaking = [r for r in led if r["leaked"] > 0]
    summary = {
        "programs": len(recs),
        "with_ledger": len(led),
        "statuses": {s: sum(1 for r in recs if r["status"] == s) for s in sorted({r["status"] for r in recs})},
        "leaked_blocks": sum(r["leaked"] for r in led),
        "leaking_programs": len(leaking),
        "violations": sum(r["violations"] for r in led),
        "violating_programs": sum(1 for r in led if r["violations"] > 0),
    }
    if args.listed:
        summary["leaked_blocks_not_listed"] = sum(r["unlisted"] for r in led)
        summary["leaking_programs_not_listed"] = sum(1 for r in leaking if r["unlisted"])
        summary["programs_listed_without_a_leak"] = sum(1 for r in led if r["listed_only"] and not r["leaked"])
    pathlib.Path(args.out).write_text(json.dumps({"summary": summary, "programs": recs}, indent=1))
    print(json.dumps(summary, indent=1))
    for r in sorted(leaking, key=lambda r: -r["leaked"])[:40]:
        print(f'{r["leaked"]:>6} / {r["allocated"]:<6} {pathlib.Path(r["program"]).name}')


if __name__ == "__main__":
    sys.exit(main())
