#!/usr/bin/env python3
"""Differential test: the in-compiler AIF engine against the Python oracle.

    python tools/aif_differential.py [--compiler build/aif2.exe]

Runs `prismio aif <src> --summary` and `tools/aif_oracle/aif.py <dump>` over the
same sources, under both collection-ownership settings, and compares the tier
distribution and every excluded-site counter.

Why this exists: tools/aif_oracle/aif.py is not throwaway. The two implementations
share no code, so a transfer function that is subtly wrong in one of them shows
up here as a differing count -- and a wrong transfer function otherwise produces
a silently wrong tier rather than a crash, months before anyone notices. AIF's
own README calls this the only reliable defence, and it is only worth anything
while the two are kept in step.

A deliberate divergence between the two is fine and should be recorded at the
site in both files. An accidental one fails this script.
"""
import argparse
import concurrent.futures
import re
import shutil
import subprocess
import os
import sys
import tempfile
from pathlib import Path

from executable import resolve_executable

REPO = Path(__file__).resolve().parent.parent
PROTOTYPE = REPO / "tools" / "aif_oracle" / "aif.py"

# Everything compared. Tier counts are the result; the rest are the exclusions,
# and they are compared too because a site one implementation declines to count
# is exactly the kind of difference that would otherwise hide a real one.
# REQUIREMENTS 15 added T4a, and adding it here is the point of adding it at
# all: a thread domain implemented in one of the two and not the other is
# exactly the silently-wrong-tier failure this script exists to catch.
TIERS = ("T0", "T1", "T2", "T3", "T4b", "T4a")
COUNTERS = ("sites", "opaque-ret", "extern-alloc", "static-ret",
            "literal-strings", "rounds",
            # INFERENCE 2.3's distribution. Compared because the tier counts
            # cannot distinguish a thread module that agrees from two that do
            # not exist -- which is what they were comparing until
            # REQUIREMENTS 15. A T4a count catches the extreme; these catch a
            # value that landed Transferred in one and Isolated in the other,
            # which moves no tier and is the likelier mistake.
            "Isolated", "Transferred", "CrossThread")
# SPEC 5.2.1's bracketing summary. Compared for the same reason the exclusions
# are: it is a *new* thing the analysis computes, so an implementation that has
# it and an oracle that does not would agree on every old number while
# disagreeing about the one being built on. `region-calls` is deliberately not
# here -- it counts call sites inside an arena, and arena placement is a codegen
# decision the oracle does not model; see report_bracketing in aif.py.
BRACKET = ("bracketable", "bracket-total", "sole-regime",
           "br-global", "br-param", "br-opaque", "br-drop", "br-shared",
           "br-multicall")


def parse_bracketing(text, out):
    m = re.search(r"^bracketable\s+(\d+)\s*/\s*(\d+)", text, re.M)
    out["bracketable"] = int(m.group(1)) if m else -1
    out["bracket-total"] = int(m.group(2)) if m else -1
    m = re.search(r"^sole-regime\s+(\d+)", text, re.M)
    out["sole-regime"] = int(m.group(1)) if m else -1
    for k in ("br-global", "br-param", "br-opaque", "br-drop", "br-shared",
              "br-multicall"):
        m = re.search(rf"^{k}\s+(\d+)", text, re.M)
        out[k] = int(m.group(1)) if m else -1


# INFERENCE 2.3's distribution. Both implementations print the same three
# labels under the same heading, so one parser serves both.
def parse_threads(text, out):
    for k in ("Isolated", "Transferred", "CrossThread"):
        m = re.search(rf"^\s+{k}\s+(\d+)\s*$", text, re.M)
        out[k] = int(m.group(1)) if m else -1


def parse_compiler(text):
    out = {}
    m = re.search(r"rounds=(\d+)", text)
    out["rounds"] = int(m.group(1)) if m else -1
    m = re.search(r"^sites\s+(\d+)\s+\(excluded: (\d+)", text, re.M)
    out["sites"] = int(m.group(1)) if m else -1
    out["literal-strings"] = int(m.group(2)) if m else -1
    m = re.search(r"^opaque-ret\s+(\d+)", text, re.M)
    out["opaque-ret"] = int(m.group(1)) if m else -1
    m = re.search(r"^extern-alloc\s+(\d+)", text, re.M)
    out["extern-alloc"] = int(m.group(1)) if m else -1
    m = re.search(r"^static-ret\s+(\d+)", text, re.M)
    out["static-ret"] = int(m.group(1)) if m else -1
    for t in TIERS:
        m = re.search(rf"^\s+{t}\s+(\d+)\s", text, re.M)
        out[t] = int(m.group(1)) if m else -1
    parse_threads(text, out)
    parse_bracketing(text, out)
    return out


def parse_oracle(text):
    out = {}
    m = re.search(r"rounds=(\d+)", text)
    out["rounds"] = int(m.group(1)) if m else -1
    m = re.search(r"^sites\s+(\d+)\s+\(excluded: (\d+)", text, re.M)
    out["sites"] = int(m.group(1)) if m else -1
    out["literal-strings"] = int(m.group(2)) if m else -1
    m = re.search(r"^opaque-ret\s+(\d+)", text, re.M)
    out["opaque-ret"] = int(m.group(1)) if m else -1
    m = re.search(r"^extern-alloc\s+(\d+)", text, re.M)
    out["extern-alloc"] = int(m.group(1)) if m else -1
    m = re.search(r"^static-ret\s+(\d+)", text, re.M)
    out["static-ret"] = int(m.group(1)) if m else -1
    for t in TIERS:
        m = re.search(rf"^\s+{t}\s+(\d+)\s+\d", text, re.M)
        out[t] = int(m.group(1)) if m else -1
    parse_threads(text, out)
    parse_bracketing(text, out)
    return out


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=REPO, **kw)


def dump_ast(compiler, source, path):
    """`source`'s AST dump, written to `path`. Returns what went wrong, or None."""
    # Straight to the file: the compiler's own dump is tens of megabytes.
    with open(path, "wb") as out:
        d = subprocess.run([compiler, "dump-ast", str(source)], stdout=out,
                           stderr=subprocess.PIPE, cwd=REPO)
    if d.returncode != 0:
        return f"dump-ast failed on {source}: {d.stderr.decode('utf-8', 'replace').strip()[:200]}"
    return None


def mode_flags(owned):
    # Both implementations default to owned collections as of 2026-08-08, which
    # is what `prismio build` analyses with. The second arm has to *ask* for the
    # pre-Level-4 model now; passing nothing would run the same analysis twice
    # and the pass would agree by construction.
    return [] if owned else ["--copyable-collections"]


def oracle_python():
    """The interpreter the oracle runs on. It is the slow half of this check, and 3.14 runs
    it about a quarter faster than 3.9; where there is no 3.14, the one running this script."""
    if sys.version_info >= (3, 14):
        return sys.executable
    return shutil.which("python3.14") or sys.executable


ORACLE_PYTHON = oracle_python()


def run_engine(compiler, source, owned):
    # Both sides run over PIR's moves at last use: the compiler makes the plan, and the
    # oracle reads which reads it took from the dump.

    # The compiler's Theta_stack is in bytes; the oracle reads a JSON dump with
    # no layout in it and can only count fields. Comparing in fields mode keeps
    # the test aimed at the inference, which is the part that can be silently
    # wrong -- the byte threshold is a documented, deliberate divergence.
    return run([compiler, "aif", str(source), "--summary", "--theta-fields"] + mode_flags(owned))


def run_oracle(dump, owned):
    return run([ORACLE_PYTHON, str(PROTOTYPE), str(dump)] + mode_flags(owned))


def compare(source, owned, got, dumped, want):
    """What is wrong with one (source, mode) pair, or None. `want` is None when
    there was no dump to give the oracle."""
    if got.returncode != 0:
        return f"compiler failed on {source}: {got.stderr.strip()[:200]}"
    if dumped:
        return dumped
    if want.returncode != 0:
        return f"oracle failed on {source}: {want.stderr.strip()[:200]}"

    a = parse_compiler(got.stdout)
    b = parse_oracle(want.stdout)

    bad = [k for k in TIERS + COUNTERS + BRACKET if a.get(k) != b.get(k)]
    if bad:
        detail = ", ".join(f"{k}: compiler={a.get(k)} oracle={b.get(k)}" for k in bad)
        return f"{source} (owned={owned}): {detail}"
    return None


def differential(compiler, sources, jobs):
    """Every (source, mode) pair's verdict, in the order the pairs are listed.

    The runs are independent but for one edge: an oracle run reads its source's
    dump. So a source's oracle runs are submitted when its dump lands, and no
    worker ever waits on another."""
    modes = (False, True)
    engine, oracle, dumped = {}, {}, {}
    # One dump per source, read by both of its oracle runs.
    with tempfile.TemporaryDirectory(prefix="aif-differential-") as scratch, \
            concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        dumps = {}
        # Listed order is submission order, so src/main.psm -- the long pole --
        # starts first.
        for i, source in enumerate(sources):
            path = Path(scratch) / f"{i:02d}-{source.stem}.json"
            dumps[pool.submit(dump_ast, compiler, source, path)] = (source, path)
        for source in sources:
            for owned in modes:
                engine[source, owned] = pool.submit(run_engine, compiler, source, owned)
        for done in concurrent.futures.as_completed(dumps):
            source, path = dumps[done]
            dumped[source] = done.result()
            if not dumped[source]:
                for owned in modes:
                    oracle[source, owned] = pool.submit(run_oracle, path, owned)
        # Collected inside the block: the dumps have to outlive the oracle runs.
        for source in sources:
            for owned in modes:
                want = oracle.get((source, owned))
                yield source, owned, compare(source, owned, engine[source, owned].result(),
                                             dumped[source], want and want.result())



def under_neutral_name(compiler):
    """A copy of `compiler` whose basename is not `prismio`, beside the original.

    A compiler *called* `prismio` is a launcher: run inside a project it hands the
    command to `.prismio/build/debug/<host>` instead of compiling anything itself,
    so a tool pointed at `build/gN/bin/prismio` silently measures whichever host
    that project last built. Two snapshots taken that way agree perfectly and mean
    nothing -- which is the failure this exists to make impossible.

    Copied beside the original rather than into a temporary directory, because
    both the runtime bitcode and the standard library are found relative to the
    executable: `<exe_dir>/../lib` and `<exe_dir>/../stdlib`. A copy anywhere else
    is a compiler with no toolchain.
    """
    import os, shutil
    compiler = os.path.abspath(compiler)
    if os.path.basename(compiler) not in ("prismio", "prismio.exe"):
        return compiler, None
    root, ext = os.path.splitext(compiler)
    neutral = f"{root}-probe-{os.getpid()}{ext}"
    shutil.copy2(compiler, neutral)
    return neutral, neutral


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", default="build/aif2.exe")
    ap.add_argument("--plan", action="store_true", help="no effect: the plan is the default")
    ap.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1),
                    help="runs at once")
    ap.add_argument("sources", nargs="*")
    args = ap.parse_args()

    # Resolved against the repo, not the caller's directory: the child processes
    # run with cwd=REPO, but Windows resolves the executable itself against the
    # *parent's* cwd, so a relative -Compiler would only work from the root.
    compiler = Path(args.compiler)
    if not compiler.is_absolute():
        compiler = REPO / compiler
    compiler = resolve_executable(compiler)
    if not compiler.exists():
        print(f"no such compiler: {compiler}")
        return 1
    args.compiler, compiler_copy = under_neutral_name(str(compiler))

    sources = [Path(s) for s in args.sources]
    if not sources:
        # The benchmark modules are the realistic programs here: wide records, per-frame
        # transients, component worlds, trees, shared maps, tasks and channels. Not
        # `suite.psm`, which imports them all and disagrees under --owned-collections
        # (docs/KNOWN_ISSUES.md, "The AIF analysis and its oracle").
        sources = [Path("src/main.psm")] + [
            Path("benchmarks/hosted/prismio") / f"{name}.psm"
            for name in ("algorithms", "compute", "memory", "data_structures", "adversarial", "io")]
        # No benchmark module uses `region`, and a region opens a scope -- so a
        # mismatch in how the two implementations number scopes would be
        # invisible without this, and scope ids are what Region(s) compares.
        sources.append(Path("tests/test_44_aif_region.psm"))
        # Level 4's fixture is the densest source of string and list sites there
        # is, and site_is_move_only is exactly what --owned-collections flips --
        # so this is where the second pass has the most to disagree about.
        sources.append(Path("tests/test_45_aif_affine_collections.psm"))
        # Item 3 put a container's contents behind a field key and made two
        # containers holding one value Shared. Both are edges in the points-to
        # graph rather than tier clauses, so a mismatch shows up as a wrong tier
        # somewhere else entirely -- and no benchmark module reads an element back
        # out of one container and pushes it into another.
        sources.append(Path("tests/test_47_aif_containers.psm"))
        sources.append(Path("tests/test_48_aif_shared_elements.psm"))
        # SPEC 8.4's E-VIEW moves nothing on any source above -- measured, 0 of
        # 433 sites -- so without this the two arms would agree by never running
        # the rule, which is the "check that cannot fail" failure mode. This
        # fixture moves exactly two sites, and view provenance is the only thing
        # that can move them.
        sources.append(Path("tests/test_53_aif_views.psm"))
        # REQUIREMENTS 15. The benchmark modules spawn (`parallel_reduction`,
        # `channel_pipeline`) and are listed above, so the `T` domain is no longer
        # reached only from here -- but they exercise one shape, the proved join, and these two are
        # still the only sources that reach the rest. Without them the two
        # implementations would agree about most of the domain by never running a
        # rule of it, which is precisely the shape of agreement this script exists
        # to distrust and precisely the shape it had while the domain was vacuous.
        # The first exercises E-SPAWN vs E-SPAWN-J and
        # T-STATIC; the second is the only source anywhere that reaches
        # T-SPAWN-SHARE, whose premise both implementations read off the
        # aliasing domain rather than off the syntax -- a shared decision, and
        # therefore one this script can only check the *consequences* of.
        sources.append(Path("tests/aif_concurrency.psm"))
        sources.append(Path("tests/aif_concurrency_shared.psm"))
        # async/await: a lazy future, a spawn block, `scope` and `spawn fut`, which are the
        # four ways a task now comes to exist and the only sources that reach them.
        sources.append(Path("tests/test_289_async_await.psm"))
        sources.append(Path("tests/test_290_scope_spawn.psm"))
        # A **builtin** is the one runtime function whose contract the oracle
        # cannot read off the AST: every extern a source declares carries its
        # own, so aif.py's fallback tables only fire for names nobody declares.
        # No source above calls `list_new_with_capacity`, so when it was added
        # and the oracle was not told, the differential agreed on all 13 sources
        # while the two implementations disagreed by 8 tiers on any program that
        # used it -- the "check that cannot fail" mode again. Verified
        # discriminating: with the oracle's tables reverted, this source reports
        # `opaque-ret: compiler=0 oracle=5`.
        sources.append(Path("tests/test_56_list_capacity.psm"))
        # SPEC 5.2.1's bracketing summary, which both implementations now
        # compute. No source above makes a function fail obligation 2 -- the
        # benchmarks store into containers they own -- so without this the two arms
        # would agree on `br-param: 0` by never exercising the clause, which is
        # the "check that cannot fail" mode again. Verified discriminating: with
        # the oracle's obligation-2 test removed, this source reports
        # `br-param: compiler=1 oracle=0`.
        sources.append(Path("tests/test_59_bracket_summary.psm"))
        # v0.1 concurrency, and the same argument a third time: `chan_send`,
        # `chan_recv` and their five siblings are builtins, so their contracts
        # live only in the two fallback tables and nothing above calls one.
        # `chan_recv` is also the only producing return that hands over an
        # allocation made on another thread, which is a fact -- `foreign` --
        # neither T0 nor arena placement may ignore. Verified discriminating:
        # with the oracle's `foreign` handling removed, this source reports
        # `T0: compiler=0 oracle=2`.
        sources.append(Path("tests/test_96_channels.psm"))
        # A-CONTAIN, both ways: one function's fresh struct in two Vecs is two
        # values (the engine and the oracle once disagreed, and no source above
        # reaches it), and an element read pushed again is one value held twice.
        sources.append(Path("tests/aif_two_vecs_factory.psm"))
        sources.append(Path("tests/test_302_struct_in_two_vecs.psm"))
        sources.append(Path("tests/test_256_string_view_pushed_twice.psm"))
        # E-PASS: a parameter handed back is a view of the argument. Nothing above
        # passes a named value through a function and stores the result.
        sources.append(Path("tests/test_405_pass_through_two_owners.psm"))
        # A payload binder is a view of its scrutinee: storing it counts the payload.
        sources.append(Path("tests/test_415_payload_stored_twice.psm"))

    failures = []
    print(f"AIF differential test -- {args.compiler} vs tools/aif_oracle/aif.py ({ORACLE_PYTHON})\n")
    for src, owned, problem in differential(args.compiler, sources, max(1, args.jobs)):
        tag = "owned" if owned else "as-is"
        if problem:
            failures.append(problem)
            print(f"  DIFFER  {src} [{tag}]")
        else:
            print(f"  agree   {src} [{tag}]")

    if compiler_copy:
        os.remove(compiler_copy)

    print()
    if failures:
        print(f"{len(failures)} disagreement(s):\n")
        for f in failures:
            print(f"  {f}")
        return 1
    print(f"In-compiler engine and oracle agree on all {len(sources)} source(s).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
