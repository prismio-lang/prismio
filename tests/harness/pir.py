"""The `pir` suite's harness tests (the design record, section 4; see tools/testkit/__init__.py)."""
import platform
import subprocess
import tempfile
from pathlib import Path

from harness.common import *


@harness_test(suite="pir")
def run_pir_plan_test():
    """The PIR plan, the default build: moves at last use (PIR_PLAN §20, P2) and drops
    on exit edges (P3).

    Each program is held to its leak count, 0 violations. The last one holds the shapes
    the plan must leave alone. Every program asserts its values, and each is also built
    without the ledger and interpreted, whose run stops at a read of what a move emptied
    or a drop ended: a balanced ledger sees neither a read of released memory nor a read
    of a nulled slot. `--pir=off` is the comparison arm: it must leak more, and
    `--pir=plan` must name the default.
    """
    print(f"\n{BLUE}--- Running pir_plan ---{RESET}")
    programs = (
        ("test_273_match_payload_returned.psm", "PASS: match payload returned", 0),
        ("test_399_move_at_last_use.psm", "PASS: move at last use", 0),
        ("test_205_return_on_one_path.psm", "return on one path: ok", 0),
        ("test_406_drops_on_exit_edges.psm", "PASS: drops on exit edges", 0),
        ("test_407_drops_declined.psm", "PASS: drops declined", 146),
    )
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-plan-") as tmp:
        exe = Path(tmp) / ("plan" + exe_suffix)
        for name, want, leaked in programs:
            source = str(TEST_DIR / name)
            for flags in (["--verify"], []):
                built = run_command([str(PRISMIO_EXE), "build", source, *flags, "-o", str(exe)])
                if built.returncode != 0:
                    problems.append(f"{name} {flags} did not build: "
                                    f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                    continue
                ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
                output = (ran.stdout or "") + (ran.stderr or "")
                if ran.returncode != 0 or want not in (ran.stdout or ""):
                    problems.append(f"{name} {flags} exited {ran.returncode} without {want!r}: "
                                    f"{elide_middle(output)}")
                elif flags and (" 0 violation(s)" not in output or f" {leaked} leaked," not in output):
                    problems.append(f"{name} is not clean under the ledger: {elide_middle(output)}")
            interpreted = run_command([str(PRISMIO_EXE), "build", source, "--pir-run", "-o", str(exe)])
            if (interpreted.returncode != 0 or want not in (interpreted.stdout or "")
                    or "pir violation" in (interpreted.stderr or "")):
                problems.append(f"{name} interpreted: exit {interpreted.returncode}: "
                                f"{elide_middle((interpreted.stdout or '') + (interpreted.stderr or ''))}")
        reported = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_399_move_at_last_use.psm"),
                                "--pir-coverage", "-o", str(Path(tmp) / "plan.ll")])
        if "pir plan: 14 read(s) take" not in (reported.stdout or ""):
            problems.append(f"test_399 did not take its 14 reads: {elide_middle(reported.stdout or '')}")
        reported = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_406_drops_on_exit_edges.psm"),
                                "--pir-coverage", "-o", str(Path(tmp) / "plan.ll")])
        if "pir plan: 9 value(s) end in an `and`/`or` arm, 5 binding(s)" not in (reported.stdout or ""):
            problems.append(f"test_406 did not plan its drops: {elide_middle(reported.stdout or '')}")
        moved = str(TEST_DIR / "test_399_move_at_last_use.psm")
        built = run_command([str(PRISMIO_EXE), "build", moved, "--pir=off", "--verify", "-o", str(exe)])
        if built.returncode != 0:
            problems.append(f"--pir=off did not build: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
        else:
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
            output = (ran.stdout or "") + (ran.stderr or "")
            if (ran.returncode != 0 or " 0 violation(s)" not in output or " leaked," not in output
                    or " 0 leaked," in output):
                problems.append(f"--pir=off should leak and run clean: {elide_middle(output)}")
        for command in (["dump-ast"], ["aif", "--summary"]):
            verb, *rest = command
            default, named, off = (
                run_command([str(PRISMIO_EXE), verb, moved, *rest, *flag])
                for flag in ([], ["--pir=plan"], ["--pir=off"]))
            if any(r.returncode != 0 for r in (default, named, off)):
                problems.append(f"{verb} refused a --pir flag")
            elif default.stdout != named.stdout:
                problems.append(f"{verb} --pir=plan differs from the default")
            elif verb == "dump-ast" and ('"take":true' not in default.stdout or '"take":true' in off.stdout):
                problems.append("dump-ast should mark takes by default and none under --pir=off")
    if problems:
        print(f"{RED}[FAIL] pir plan{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir plan: moves and drops are clean, right and interpreted alike{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_signatures_test():
    """What each function does with its parameters (PIR_PLAN §10.1a, pir.signatures): one
    shape per record, and the functions that must have none."""
    print(f"\n{BLUE}--- Running pir_signatures ---{RESET}")
    program = """struct N { v: Vec<Int>, name: String }
struct H { item: N }
fn pick(a: N, b: N, c: Bool) -> N { if c { return a }
    return b }
fn wrap(sink a: N) -> H { return H { item: a } }
fn read(a: N) -> Int { return a.v.length }
fn view(h: H) -> N { return h.item }
fn keep(sink a: N, inout out: Vec<N>) { out.push(a) }
fn passes(a: N, b: N, c: Bool) -> N { return pick(b, a, c) }
fn viewed(h: H) -> N { return view(h) }
fn carried(a: H, n: Int) -> N {
    let mut x = N { v: [], name: "" }
    for i in 0..<n { x = view(wrap(x)) }
    return view(a)
}
fn main() -> Int { return 0 }
"""
    want = [
        "pick__Struct_N_Struct_N_Bool answers 0,1 exact",
        "wrap__Struct_N keeps 0",
        "view__Struct_H answers 0",
        "keep__Struct_N_List_Struct_N keeps 0",
        "passes__Struct_N_Struct_N_Bool answers 0,1",
        "viewed__Struct_H answers 0",
        "carried__Struct_H_Int answers 0",
    ]
    problems = []
    source = scratch() / "signatures.psm"
    source.write_text(program, encoding="utf-8")
    reported = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-coverage",
                            "-o", str(scratch() / "signatures.ll")])
    out = reported.stdout or ""
    if reported.returncode != 0 or "  signatures:\n" not in out:
        problems.append(f"no signatures: {elide_middle(out + (reported.stderr or ''))}")
    else:
        got = [line.strip() for line in out.split("  signatures:\n", 1)[1].splitlines()
               if line.startswith("    ")]
        if got != want:
            problems.append(f"signatures were {got}, wanted {want}")
    if problems:
        print(f"{RED}[FAIL] pir signatures{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir signatures: each shape has its record{RESET}")
    return True
