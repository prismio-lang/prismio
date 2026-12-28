"""The `pir` suite's harness tests (the design record, section 4; see tools/testkit/__init__.py)."""
import os
import platform
import re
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
    of a nulled slot.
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
        dumped = run_command([str(PRISMIO_EXE), "dump-ast", str(TEST_DIR / "test_399_move_at_last_use.psm")])
        if dumped.returncode != 0 or '"take":true' not in dumped.stdout:
            problems.append("dump-ast should mark takes")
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


@harness_test(suite="pir")
def run_pir_settle_test():
    """Ownership settlement at pass-through calls (PIR_PLAN §7.5, §10.1a, pir.settle):
    releases losing unique-heap struct arguments, declines duplicates, field-returning
    callees, and counted holders."""
    print(f"\n{BLUE}--- Running pir_settle ---{RESET}")
    cases = (
        (
            "owned_fields",
            """import std.string
struct Item { label: String, x: Int }
fn choose(a: Item, b: Item, first: Bool) -> Item {
    if (first) { return a }
    return b
}
fn get(first: Bool) -> Item {
    let a = Item { label: "first-long-string-".concat(1.toString()), x: 11 }
    let b = Item { label: "second-long-string-".concat(2.toString()), x: 22 }
    return choose(a, b, first)
}
fn main() -> Int {
    return (get(true).x - 11) + (get(false).x - 22)
}
""",
            " 8 allocated, 8 released, 0 leaked, 0 violation(s)",
        ),
        (
            "same_arg",
            """struct Point { x: Int, y: Int }
fn pick(a: Point, b: Point) -> Point {
    if (a.x > b.x) { return a }
    return b
}
fn test() -> Point {
    let a = Point { x: 5, y: 6 }
    return pick(a, a)
}
fn main() -> Int { return test().x - 5 }
""",
            " 0 violation(s)",
        ),
        (
            "field_of_param",
            """import std.string
struct Item { label: String, x: Int }
struct Box { item: Item }
fn pickField(a: Box, b: Box) -> Item {
    if (a.item.x > b.item.x) { return a.item }
    return b.item
}
fn test() -> Item {
    let a = Box { item: Item { label: "alpha-long-label", x: 5 } }
    let b = Box { item: Item { label: "beta-long-label!", x: 7 } }
    return pickField(a, b)
}
fn main() -> Int { return test().x - 7 }
""",
            " 0 violation(s)",
        ),
        (
            "counted_holder",
            """struct Point { x: Int, y: Int }
fn pick(a: Point, b: Point) -> Point {
    if (a.x > b.x) { return a }
    return b
}
fn main() -> Int {
    let a = Point { x: 5, y: 6 }
    let b = Point { x: 7, y: 8 }
    let mut out: Vec<Point> = []
    out.push(pick(a, b))
    return out[0].x - 7
}
""",
            " 4 allocated, 3 released, 1 leaked, 0 violation(s)",
        ),
    )
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-settle-") as tmp:
        tmp = Path(tmp)
        exe = tmp / ("settle" + exe_suffix)
        for name, program, want_plan in cases:
            source = tmp / f"{name}.psm"
            source.write_text(program, encoding="utf-8")
            for label, flags, want in (("plan", [], want_plan), ("debug", ["--debug"], " 0 violation(s)")):
                built = run_command([str(PRISMIO_EXE), "build", str(source), "--verify", *flags, "-o", str(exe)])
                if built.returncode != 0:
                    problems.append(f"{name} {label} build failed: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
                    continue
                ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
                output = (ran.stdout or "") + (ran.stderr or "")
                if ran.returncode != 0 or want not in output:
                    problems.append(f"{name} {label} exited {ran.returncode}, wanted {want!r}: {elide_middle(output)}")
            interpreted = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-run", "-o", str(exe)])
            if interpreted.returncode != 0 or "pir violation" in (interpreted.stderr or ""):
                problems.append(f"{name} interpreted failed ({interpreted.returncode}): "
                                f"{elide_middle((interpreted.stdout or '') + (interpreted.stderr or ''))}")
        t269 = str(TEST_DIR / "test_269_struct_pass_through_escapes.psm")
        for label, flags, want in (("plan", [], " 13 allocated, 6 released, 7 leaked, 0 violation(s)"),):
            built = run_command([str(PRISMIO_EXE), "build", t269, "--verify", *flags, "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"test_269 {label} build failed: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
            output = (ran.stdout or "") + (ran.stderr or "")
            if ran.returncode != 0 or "PASS" not in (ran.stdout or "") or want not in output:
                problems.append(f"test_269 {label} exited {ran.returncode}, wanted {want!r}: {elide_middle(output)}")
    if problems:
        print(f"{RED}[FAIL] pir settle{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir settle: losing arguments released safely, declines hold{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_p6_test():
    """P6 storage agreement (mixed frame/heap bindings), pir.parts, and PirOp.DELEGATE."""
    print(f"\n{BLUE}--- Running pir_p6 ---{RESET}")
    cases = (
        (PROJECT_ROOT / "docs" / "pir_impact" / "probes" / "mixed_frame_heap_binding.psm",
         " 51 allocated, 51 released, 0 leaked, 0 violation(s)"),
        (TEST_DIR / "test_58_region_serves.psm",
         " 103 allocated, 103 released, 0 leaked, 0 violation(s)"),
        (TEST_DIR / "test_382_nested_structs_owned.psm",
         " 200 allocated, 200 released, 0 leaked, 0 violation(s)"),
        (TEST_DIR / "test_map_in_struct.psm",
         " 3251 allocated, 3251 released, 0 leaked, 0 violation(s)"),
    )
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-p6-") as tmp:
        exe = Path(tmp) / ("p6" + exe_suffix)
        for source, want in cases:
            built = run_command([str(PRISMIO_EXE), "build", str(source), "--verify", "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{source.name} build failed: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
            output = (ran.stdout or "") + (ran.stderr or "")
            if ran.returncode != 0 or want not in output:
                problems.append(f"{source.name} exited {ran.returncode}, wanted {want!r}: {elide_middle(output)}")
        rep = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_382_nested_structs_owned.psm"),
                           "--pir-coverage", "-o", str(Path(tmp) / "delegate.ll")])
        if rep.returncode != 0 or "1 field(s) delegated to holder" not in (rep.stdout or ""):
            problems.append(f"delegate did not trigger on test_382: {elide_middle((rep.stdout or '') + (rep.stderr or ''))}")
    if problems:
        print(f"{RED}[FAIL] pir p6{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir p6: storage agreement, parts, and delegate hold{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_p7_test():
    """P7, the PIR-to-AIF constraint emitter (the default): leak ledger parity
    across binding keys, field stores, temporary hoists, inline `??`, `expect(...)`, and
    refuted tier/placement pins."""
    print(f"\n{BLUE}--- Running pir_p7 ---{RESET}")
    cases = (
        ("test_272_temporary_hoists.psm", " 551 allocated, 551 released, 0 leaked, 0 violation(s)"),
        ("test_320_field_store_release.psm", " 14042 allocated, 14042 released, 0 leaked, 0 violation(s)"),
        ("test_322_binding_keys.psm", " 8039 allocated, 8039 released, 0 leaked, 0 violation(s)"),
        ("test_452_string_binding_held.psm", " 46 allocated, 45 released, 1 leaked, 0 violation(s)"),
        ("coalesce_probe.psm", " 6 allocated, 6 released, 0 leaked, 0 violation(s)"),
        ("test_502_checked_arithmetic.psm", " 2 allocated, 2 released, 0 leaked, 0 violation(s)"),
        ("test_602_coalesce_of_binding_returned.psm", " 13 allocated, 13 released, 0 leaked, 0 violation(s)"),
        ("test_603_store_through_slice_parameter.psm", " 354 allocated, 354 released, 0 leaked, 0 violation(s)"),
    )
    negatives = (
        ("neg_25_pin_refuted.psm", "error[P5002]:"),
        ("neg_26_placement_pin_refuted.psm", "error[P5005]:"),
    )
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-p7-") as tmp:
        exe = Path(tmp) / ("p7" + exe_suffix)
        for name, want in cases:
            source = str(TEST_DIR / name)
            built = subprocess.run(
                [str(PRISMIO_EXE), "build", source, "--verify", "-o", str(exe)],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            if built.returncode != 0:
                problems.append(f"{name} build failed: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
            output = (ran.stdout or "") + (ran.stderr or "")
            if ran.returncode != 0 or want not in output:
                problems.append(f"{name} exited {ran.returncode}, wanted {want!r}: {elide_middle(output)}")
        for name, want in negatives:
            source = str(TEST_DIR / name)
            built = subprocess.run(
                [str(PRISMIO_EXE), "build", source, "-o", str(exe)],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            output = (built.stdout or "") + (built.stderr or "")
            if built.returncode == 0 or want not in output:
                problems.append(f"{name} exited {built.returncode}, wanted {want!r}: {elide_middle(output)}")
    if problems:
        print(f"{RED}[FAIL] pir p7{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir p7: PIR-to-AIF emitter matches ledger and pin diagnostics{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_coverage_test():
    """Constructs PIR once refused: each program's functions are built into PIR, so the
    reason no longer appears under `--pir-coverage`."""
    print(f"\n{BLUE}--- Running pir_coverage ---{RESET}")
    cases = (
        ("test_116_trait_objects.psm", ("dyn make", "dyn call")),
        ("test_498_closure_branches.psm", ("untyped expression",)),
        ("test_170_match_switch.psm", ("match on a computed pattern",)),
        ("test_572_void_let_and_inout_string.psm", ("operand with no value",)),
        ("test_44_aif_region.psm", ("region",)),
        ("test_277_guard_dyn_call.psm", ("dyn call",)),
        ("test_84_task_release.psm", ("spawn", "join")),
        ("test_69_task_results.psm", ("operand with no value",)),
        ("test_289_async_await.psm", ("async fn\t",)),
        ("test_404_references.psm", ("address of a place\t",)),
        ("test_130_list_alias_scopes.psm", ("aliased inout argument\t",)),
        ("test_80_data_view_conversion.psm", ("data element field", "index read of a value that is not a container")),
    )
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-cov-") as tmp:
        exe = Path(tmp) / ("cov" + exe_suffix)
        for name, reasons in cases:
            built = subprocess.run(
                [str(PRISMIO_EXE), "build", str(TEST_DIR / name), "--pir-coverage", "-o", str(exe)],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            output = (built.stdout or "") + (built.stderr or "")
            if built.returncode != 0 or "covered" not in output:
                problems.append(f"{name} exited {built.returncode}: {elide_middle(output)}")
                continue
            for reason in reasons:
                if any(line.strip().startswith(reason.rstrip("\t") + "\t") for line in output.splitlines()):
                    problems.append(f"{name}: a function is refused again ({reason})")
    if problems:
        print(f"{RED}[FAIL] pir coverage{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir coverage: the constructs are built{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/pir_emit_leaves.psm", "tests/pir_emit_branches.psm",
                  "tests/pir_emit_loops.psm",
                  "tests/pir_emit_calls.psm",
                  "tests/pir_emit_forms.psm"])
def run_pir_emit_test():
    """`--pir-emit` (PIR_PLAN, P9): the number functions come from PIR and behave as before.

    With and without overflow checks, both builds print the same and end on the same trap.
    """
    print(f"\n{BLUE}--- Running pir_emit ---{RESET}")
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    problems = []
    for name, lowered in (("pir_emit_leaves.psm", 11), ("pir_emit_branches.psm", 7),
                          ("pir_emit_loops.psm", 9),
                          ("pir_emit_calls.psm", 14),
                          ("pir_emit_forms.psm", 8)):
        source = str(TEST_DIR / name)
        for checks in ([], ["--overflow-checks"]):
            outputs = []
            for emit in (["--no-pir-emit"], ["--pir-emit", "--pir-coverage"]):
                exe = scratch() / ("pir_emit" + exe_suffix)
                built = run_command([str(PRISMIO_EXE), "build", source, *checks, *emit, "-o", str(exe)])
                if built.returncode != 0:
                    problems.append(f"{name} {checks + emit} did not build: "
                                    f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                    break
                # The library's functions that qualify are counted with the program's.
                found = re.search(r"pir emit: (\d+) function", built.stdout or "")
                if "--pir-emit" in emit and (not found or int(found.group(1)) < lowered):
                    problems.append(f"{name} {checks + emit} did not lower {lowered} functions: "
                                    f"{elide_middle(built.stdout or '')}")
                ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                                     errors="replace")
                outputs.append((ran.returncode, ran.stdout, ran.stderr))
                cleanup_files(exe)
            if len(outputs) == 2 and outputs[0] != outputs[1]:
                problems.append(f"{name} {checks}: {outputs[0]} became {outputs[1]}")
            if outputs and "division by zero" not in outputs[0][2]:
                problems.append(f"{name} {checks}: the last call did not trap: {outputs[0]}")
    if problems:
        print(f"{RED}[FAIL] pir_emit{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] the lowered functions behave as the statements' walk does{RESET}")
    return True


# Each fixture of `run_pir_emit_memory_test`: the functions that must come from PIR, by name,
# and the command lines that run it, the ones that trap among them.
_PIR_MEMORY_FIXTURES = {
    "pir_emit_void.psm": (
        ["check__Int", "pair__Int", "countdown__Int", "walkRange__Int", "walkWhile__Int",
         "pick__Int_Int", "ignored__Int", "discards__Int", "nothing__Void"],
        [[], ["d"], ["dd"], ["ddd"], ["dddd"]]),
    "pir_emit_builtins.psm": (
        ["digit__Int", "line__Void", "externs__Int", "says__Int", "extremes__Int_Int", "floats__Float",
         "bits__Int", "checked__Int", "both__Int_Int", "takes__Opt_Int", "found__Int", "must__Int",
         "never__Int"],
        [[], *[["a" * n] for n in range(1, 9)]]),
    "pir_emit_strings.psm": (
        ["same__String_String", "greeting__String", "ordered__String_String", "measure__String",
         "hash__String", "vowels__String", "begins__String", "passes__String_String",
         "chosen__String_Int", "length__String", "byteAt__String_Int", "charAt__String_Int",
         "compare__String_String", "startsWith__String_String"],
        [[], ["a"], ["aa"]]),
    "pir_emit_structs.psm": (
        ["read__Struct_Point", "wide__Struct_Point", "named__Struct_Point", "write__Struct_Point_Int",
         "chain__Struct_Point_Int", "bump__Struct_Point", "spin__Struct_Point_Int",
         "divide__Struct_Point_Int"],
        [[], ["a"]]),
    "pir_emit_collections.psm": (
        ["first__List_Int", "at__List_Int_Int", "put__List_Int_Int_Int", "size__List_Int", "ends__List_Int",
         "inside__Struct_Bag_Int", "arr__Array_Int_Int", "arrSet__Array_Int_Int", "bytes__List_U8_Int",
         "scaled__List_Float_Int", "sliceAt__Slice_Int_Int", "sliceSet__Slice_Int_Int", "literal__Int",
         "large__Int", "zeros__Int"],
        [[], *[["a" * n] for n in range(1, 11)]]),
    "test_740_pir_lent_globals.psm": (
        ["readNumbers__Void", "readText__Void", "readStruct__Void", "readMap__Void", "readNested__Void",
         "beforeAndAfter__Void", "acrossReplace__Void", "growInLoop__Void", "sumWords__Void",
         "shadowed__List_Int", "argumentsInOrder__Void", "argumentsInOrderKept__Void"],
        [[]]),
    "test_741_pir_stores.psm": (
        ["setLiteral__Void", "setMade__Int", "setFromParameter__String", "setFromField__Void",
         "setVec__Int", "setItem__Int", "setStruct__Int", "setMap__Void", "setNumbers__Int",
         "writeLiteral__Struct_Holder", "writeMade__Struct_Holder_Int",
         "writeFromParameter__Struct_Holder_String", "writeFromField__Struct_Holder",
         "writeFromGlobal__Struct_Holder", "writeItem__Struct_Holder_Int", "writeVec__Struct_Holder_Int",
         "writeNumbers__Struct_Holder_Int", "writeGlobalField__Int", "writeLocal__Struct_Holder_Int",
         "writeLocalInArm__Struct_Holder_Int", "writeTwice__Struct_Holder"],
        [[]]),
    "test_742_pir_nested.psm": (
        ["row__Int", "build__Int", "total__List_List_Int", "corner__List_List_Int",
         "lengths__List_List_Int", "addRow__List_List_Int_Int", "setRow__List_List_Int_Int_Int",
         "pushInto__List_List_Int_Int_Int", "global__Int", "grow__Int_Int", "fieldRows__Struct_Grid",
         "putMaybe__Struct_Grid_Int_Int", "shorten__List_Int_Int", "shortenRows__List_List_Int_Int",
         "shortenNames__List_String_Int", "roomFor__List_Int_Int"],
        [[]]),
    "test_743_pir_lent_stores.psm": (
        ["pushField__List_String_Struct_Store", "pushElement__List_String_Struct_Store_Int",
         "pushGlobal__List_String", "setElement__List_String_Struct_Store_Int",
         "pushAll__List_String_Struct_Store", "wordLength__Struct_Store"],
        [[]]),
    "test_744_pir_element_reread.psm": (["next__Void", "fieldRead__Void"], [[]]),
}


@harness_test(suite="pir", reads=["tests/" + name for name in _PIR_MEMORY_FIXTURES])
def run_pir_emit_memory_test():
    """`--pir-emit` over functions that release nothing: externs, `Void`, builtins and reads and
    writes through borrowed values. Each named function is lowered, and both builds print the
    same and end the same way, with and without overflow checks.
    """
    print(f"\n{BLUE}--- Running pir_emit_memory ---{RESET}")
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    problems = []
    for name, (functions, cases) in _PIR_MEMORY_FIXTURES.items():
        source = str(TEST_DIR / name)
        for checks in ([], ["--overflow-checks"]):
            runs = []
            for emit in (["--no-pir-emit"], ["--pir-emit", "--pir-coverage"]):
                exe = scratch() / ("pir_memory" + exe_suffix)
                built = run_command([str(PRISMIO_EXE), "build", source, *checks, *emit, "-o", str(exe)])
                if built.returncode != 0:
                    problems.append(f"{name} {checks + emit} did not build: "
                                    f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                    break
                if "--pir-emit" in emit:
                    said = set((built.stdout or "").splitlines())
                    for function in functions:
                        if f"pir lowered: {function}" not in said:
                            problems.append(f"{name} {checks}: {function} was not lowered")
                outputs = []
                for args in cases:
                    ran = subprocess.run([str(exe), *args], capture_output=True, text=True,
                                         encoding="utf-8", errors="replace")
                    outputs.append((ran.returncode, ran.stdout, ran.stderr))
                runs.append(outputs)
                cleanup_files(exe)
            if len(runs) == 2:
                for args, walked, lowered in zip(cases, runs[0], runs[1]):
                    if walked != lowered:
                        problems.append(f"{name} {checks} {args}: {walked} became {lowered}")
    if problems:
        print(f"{RED}[FAIL] pir_emit_memory{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] the lowered functions behave as the statements' walk does{RESET}")
    return True

@harness_test(suite="pir")
def run_pir_emit_owned_test():
    """`--pir-emit` over functions that own memory (PIR_PLAN, P9, pir.lower_owned).

    Each named function comes from PIR, both builds print the same, and the ledger ends at
    nothing leaked and nothing released twice.
    """
    print(f"\n{BLUE}--- Running pir_emit_owned ---{RESET}")
    exe = scratch() / ("pir_owned" + (".exe" if platform.system() == "Windows" else ""))
    fixtures = (("pir_emit_owned.psm", ("twoExits__Int", "pick__Int", "inArm__Int",
                                         "unsafeBlock__Int", "bothReturn__Int", "nestedBoth__Int",
                                         "shadow__Int", "outOfArm__Int",
                                         "returned__Int", "returnedPast__Int", "lent__Int", "lentTwice__Int",
                                         "lentPair__Int", "lentInCondition__Int",
                                         "discarded__Int", "lentInLoop__Int", "literals__Int", "literal__Int",
                                         "report__Int", "lentToPassThrough__Int",
                                         "passedBack__Int", "boundBack__Int", "boundSlice__Int",
                                         "parameterBack__String_Int", "counted__Struct_Tally_Int",
                                         "countOnly__Struct_Tally_Int",
                                         "concat__String_String",
                                         "maybe__Int", "maybeThrough__Int", "maybeBack__Opt_Int_Int")),
                ("pir_emit_named.psm", ("arithmetic__Int", "branches__Int", "shadowed__Int",
                                         "early__Int", "traps__Int_Int",
                                         "loops__Int", "nested__Int", "outEarly__Int",
                                         "picked__Int", "shadowedCounter__Int")),
                ("test_644_pir_structs.psm", ("point__Int", "bound__Int", "called__Int",
                                              "passedOn__Int", "lentLiteral__Int", "inLoop__Int",
                                              "written__Int", "named__Int", "fromBinding__Int",
                                              "lengths__Int")),
                ("test_645_pir_reassigned.psm", ("appended__Int", "chosen__Int", "replaced__Int",
                                                 "inRegion__Int")),
                ("test_646_pir_sink.psm", ("take__String", "keep__String", "back__String",
                                           "passOn__String", "local__Int", "temporary__Int",
                                           "stored__Int", "handedBack__Int", "sometimes__Int",
                                           "inLoop__Int")),
                ("test_648_pir_nested_structs.psm", ("literal__Int", "deep__Int", "beside__Int",
                                                     "fromCall__Int", "fromLocal__Int",
                                                     "returned__Int", "main")),
                ("test_649_pir_payload_match.psm", ("pick__Int", "measure__Struct_Shape",
                                                    "partly__Struct_Shape", "textOf__Struct_Shape",
                                                    "held__Int", "matched__Int", "main")),
                ("test_760_pir_temporary_fields.psm", ("scalar__Int", "measured__Int", "compared__Int",
                                                       "lent__Int", "joined__Int", "tested__Int",
                                                       "last__Struct_Holder", "returned__Int", "main")),
                ("test_761_pir_inout_locals.psm", ("local__Int", "localVec__Int", "words__Int",
                                                   "branched__Int", "looped__Int", "fields__Int",
                                                   "inField__Struct_Shelf_Int", "main")),
                ("test_762_pir_second_names.psm", ("moved__Int", "borrowed__Struct_Box",
                                                   "fromLocal__Int", "reassigned__Int_Struct_Item",
                                                   "fieldAssigned__Int_String", "picked__Struct_Box_Int",
                                                   "arrays__Int", "main")),
                ("test_763_pir_arm_drops.psm", ("both__Int", "either__Int", "nested__Int", "lentToCall__Int",
                                                "compared__Int", "split__Int", "main")),
                ("test_764_pir_struct_fields.psm", ("inner__Int", "empty__Int", "filled__Int",
                                                    "built__Int", "framed__Int", "early__Int",
                                                    "inLoop__Int", "main")),
                ("test_765_pir_declared_and_elements.psm", ("zeroed__Int", "counted__String", "nested__Int",
                                                            "main")),
                ("test_766_pir_copied_and_returned.psm", ("ofParameter__Struct_Named_Int", "main")),
                ("test_780_pir_optionals.psm", ("line__Int", "build__Int", "sum__Opt_Struct_Node",
                                                "measured__Int", "spells__Int_String", "half__Int",
                                                "narrowed__Int", "chosen__Int", "main")),
                ("test_781_pir_tasks.psm", ("kept__Int", "scoped__Int", "future__Int", "produce__Ptr_Int",
                                            "drain__Ptr", "piped__Int", "main")),
                ("test_782_pir_dyn_make.psm", ("viaDyn__Struct_dyn$Shape_Int", "measured__Int", "main")),
                ("test_783_pir_dispatch.psm", ("computed__String_Int", "sizeOf__Int", "ofLocal__Int", "main")))
    problems = []
    for name, lowered in fixtures:
        source = str(TEST_DIR / name)
        for checks in ([], ["--verify"]):
            outputs = []
            ledgers = []
            for emit in (["--no-pir-emit"], ["--pir-emit", "--pir-coverage"]):
                built = run_command([str(PRISMIO_EXE), "build", source, *checks, *emit, "-o", str(exe)])
                if built.returncode != 0:
                    problems.append(f"{name} {checks + emit} did not build: "
                                    f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                    break
                said = (built.stdout or "").splitlines()
                for function in lowered if "--pir-emit" in emit else ():
                    if f"pir lowered: {function}" not in said:
                        why = [line for line in said if line.startswith(f"pir refused: {function}:")]
                        problems.append(f"{name}: {function} was not lowered {why}")
                ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                                     errors="replace")
                text = (ran.stdout or "") + (ran.stderr or "")
                outputs.append((ran.returncode, ran.stdout))
                if checks:
                    counted = re.search(r"(\d+) allocated, (\d+) released", text)
                    ledgers.append(counted.groups() if counted else None)
                if ran.returncode != 0:
                    problems.append(f"{name} {checks + emit} exited {ran.returncode}: {elide_middle(text)}")
                elif checks and (" 0 leaked," not in text or " 0 violation(s)" not in text):
                    problems.append(f"{name} {emit} is not clean under the ledger: {elide_middle(text)}")
                cleanup_files(exe)
            if checks and (len(set(ledgers)) != 1 or ledgers[0] is None or ledgers[0][0] == "0"):
                problems.append(f"{name}: the ledgers differ or counted nothing: {ledgers}")
            if len(outputs) == 2 and outputs[0] != outputs[1]:
                problems.append(f"{name} {checks}: {outputs[0]} became {outputs[1]}")
    if problems:
        print(f"{RED}[FAIL] pir_emit_owned{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] owned functions lowered from PIR release what the walk releases{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_emit_facts_named_test():
    """Range facts in functions that keep names (PIR_PLAN, P9, pir.facts_ranges).

    Each function of test_784 adds its own constant. An addition that can wrap must carry no
    `nsw`, one the facts bound must, and both builds print the same.
    """
    print(f"\n{BLUE}--- Running pir_emit_facts_named ---{RESET}")
    source = TEST_DIR / "test_784_pir_facts_named.psm"
    ir = scratch() / "facts_named.ll"
    exe = scratch() / ("facts_named" + (".exe" if platform.system() == "Windows" else ""))
    built = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-emit", "--pir-coverage",
                         "-o", str(ir)])
    text = (built.stdout or "") + (built.stderr or "")
    if built.returncode != 0:
        print(f"{RED}[FAIL] pir_emit_facts_named: {elide_middle(text)}{RESET}")
        return False
    problems = [line for line in text.splitlines() if line.startswith("pir refused:")]
    emitted = ir.read_text(encoding="utf-8", errors="replace")
    bounded = {1000007, 1000008, 1000009, 1000016}
    for constant in range(1000001, 1000018):
        found = re.findall(rf"= (?:add|sub)( nsw)? i(?:32|64) [^,]*, {constant}$", emitted, re.M)
        if not found:
            problems.append(f"no addition of {constant} in the IR")
        elif any(bool(mark) != (constant in bounded) for mark in found):
            expected = "no `nsw`" if constant not in bounded else "`nsw`"
            problems.append(f"the addition of {constant} should carry {expected}")
    outputs = []
    for emit in (["--no-pir-emit"], ["--pir-emit"]):
        built = run_command([str(PRISMIO_EXE), "build", str(source), *emit, "-o", str(exe)])
        if built.returncode != 0:
            problems.append(f"{emit} did not build: {elide_middle((built.stderr or ''))}")
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                             errors="replace")
        outputs.append((ran.returncode, ran.stdout))
        cleanup_files(exe)
    if len(outputs) == 2 and outputs[0] != outputs[1]:
        problems.append(f"{outputs[0]} became {outputs[1]}")
    if problems:
        print(f"{RED}[FAIL] pir_emit_facts_named{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] facts in functions that keep names mark only what cannot wrap{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_emit_versions_test():
    """`--pir-emit` over loops that read and write collections (PIR_PLAN, P9).

    The walk emits each such loop with its guards and versions and takes the body from PIR.
    Each named function comes from PIR, output and exit match the walk's, with and without
    overflow checks, up to and including a subscript out of range, and the ledgers agree.
    """
    print(f"\n{BLUE}--- Running pir_emit_versions ---{RESET}")
    exe = scratch() / ("pir_versions" + (".exe" if platform.system() == "Windows" else ""))
    source = str(TEST_DIR / "pir_emit_versions.psm")
    lowered = ("sum__List_Int", "zero__List_Int", "copyInto__List_Int_List_Int",
               "pushAll__List_Int_List_Int", "descending__List_Int", "pairs__List_Int",
               "sortInPlace__List_Int", "held__List_Int", "walkPast__List_Int_Int",
               "scaled__List_Int_Int", "sieve__List_Int", "digest__List_Int", "find__List_Int_Int")
    problems = []
    for checks in ([], ["--overflow-checks"], ["--verify"]):
        runs = []
        for emit in (["--no-pir-emit"], ["--pir-emit", "--pir-coverage"]):
            built = run_command([str(PRISMIO_EXE), "build", source, *checks, *emit, "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{checks + emit} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                break
            said = (built.stdout or "").splitlines()
            for function in lowered if "--pir-emit" in emit else ():
                if f"pir lowered: {function}" not in said:
                    why = [line for line in said if line.startswith(f"pir refused: {function}:")]
                    problems.append(f"{function} was not lowered {why}")
            outputs = []
            for args in ([], ["40"], ["41"]):
                ran = subprocess.run([str(exe), *args], capture_output=True, text=True,
                                     encoding="utf-8", errors="replace")
                ledger = re.search(r"aif-verify: (\d+ allocated.*)", ran.stderr or "")
                outputs.append((ran.returncode, ran.stdout, ledger.group(1) if ledger else None))
            runs.append(outputs)
            cleanup_files(exe)
        # Only a `limit` past the end may fail: the plain run reaches its `return`.
        for outputs in runs:
            if outputs[0][0] != 0:
                problems.append(f"{checks}: the run without arguments failed with {outputs[0][0]}")
        # `held` makes a string an iteration, up to its `break`, and releases each one.
        if checks == ["--verify"]:
            for outputs in runs:
                counted = re.match(r"(\d+) allocated", outputs[0][2] or "")
                if counted is None or int(counted.group(1)) < 16 or " 0 leaked, 0 violation" not in outputs[0][2]:
                    problems.append(f"the ledger does not count the loop's strings: {outputs[0][2]}")
        if len(runs) == 2 and runs[0] != runs[1]:
            for args, walked, from_pir in zip(([], ["40"], ["41"]), runs[0], runs[1]):
                if walked != from_pir:
                    problems.append(f"{checks} {args}: {walked} became {from_pir}")
    if problems:
        print(f"{RED}[FAIL] pir_emit_versions{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] versioned loops over PIR bodies behave as the walk's{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_emit_covered_match_test():
    """A `match` that covers its enum has no way past its arms (PIR_PLAN, P9).

    The result's slot is stored only in the arms, so a fall-through edge would read it unset.
    Under `--pir-emit` that edge is `unreachable`.
    """
    print(f"\n{BLUE}--- Running pir_emit_covered_match ---{RESET}")
    out = scratch() / "pir_covered_match.ll"
    source = str(TEST_DIR / "test_170_match_switch.psm")
    built = run_command([str(PRISMIO_EXE), "build", source, "--pir-emit", "--pir-coverage", "-o", str(out)])
    problems = []
    if built.returncode != 0:
        problems.append(f"did not build: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
    else:
        if "pir lowered: turn__Enum_Dir" not in (built.stdout or "").splitlines():
            problems.append("turn__Enum_Dir was not lowered")
        body = re.search(r"^define [^\n]*@turn__Enum_Dir\(.*?^}", out.read_text(), re.M | re.S)
        if body is None or "unreachable" not in body.group(0):
            problems.append("turn__Enum_Dir has no unreachable default")
    cleanup_files(out)
    if problems:
        print(f"{RED}[FAIL] pir_emit_covered_match{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] a covered match reads no unset result{RESET}")
    return True


@harness_test(suite="pir", reads=["src/pir/facts_rules.psm", "tests/probes/facts_rules_check.psm"])
def run_pir_facts_rules_test():
    """Every transfer rule of the interval facts (src/pir/facts_rules.psm), which both the
    walk over the AST and the one over PIR use, against what the operation does at run
    time: each small interval and each type's edges, and each value inside them."""
    print(f"\n{BLUE}--- Running pir_facts_rules ---{RESET}")
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    root = scratch() / "facts_rules"
    (root / "pir").mkdir(parents=True, exist_ok=True)
    rules = (PROJECT_ROOT / "src" / "pir" / "facts_rules.psm").read_text(encoding="utf-8")
    (root / "pir" / "facts_rules.psm").write_text(rules, encoding="utf-8")
    probe = (TEST_DIR / "probes" / "facts_rules_check.psm").read_text(encoding="utf-8")
    (root / "main.psm").write_text(probe, encoding="utf-8")
    exe = root / ("check" + exe_suffix)
    built = run_command([str(PRISMIO_EXE), "build", str(root / "main.psm"), "-o", str(exe)])
    if built.returncode != 0:
        print(f"{RED}[FAIL] pir_facts_rules: {elide_middle((built.stdout or '') + (built.stderr or ''))}{RESET}")
        return False
    ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
    if ran.returncode != 0 or " 0 failures" not in ran.stdout:
        print(f"{RED}[FAIL] pir_facts_rules: {elide_middle(ran.stdout)}{RESET}")
        return False
    print(f"{GREEN}[PASS] pir_facts_rules: {ran.stdout.strip()}{RESET}")
    return True


@harness_test(suite="pir")
def run_walk_leak_fixtures_test():
    """The fixtures for two leaks of the statements' walk end with nothing live, with and
    without `--pir-emit`.
    """
    print(f"\n{BLUE}--- Running walk_leak_fixtures ---{RESET}")
    exe = scratch() / ("walk_leak" + (".exe" if platform.system() == "Windows" else ""))
    problems = []
    for name in ("test_643_return_lends_temporary.psm", "test_647_return_views_local.psm"):
        for emit in (["--no-pir-emit"], ["--pir-emit"]):
            built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / name), "--verify", *emit,
                                 "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{name} {emit} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                                 errors="replace")
            text = (ran.stdout or "") + (ran.stderr or "")
            if ran.returncode != 0 or " 0 leaked," not in text or " 0 violation(s)" not in text:
                problems.append(f"{name} {emit} exited {ran.returncode}: {elide_middle(text)}")
            cleanup_files(exe)
    if problems:
        print(f"{RED}[FAIL] walk_leak_fixtures{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] the fixtures end with nothing live{RESET}")
    return True


def _debug_metadata(ir: str, names):
    """Per function in `names`: the variables (name, argument number, line, scope lines) and
    the lines its instructions carry."""
    nodes = dict(re.findall(r"^(![0-9]+) = (?:distinct )?(.*)$", ir, re.M))

    def field(node, name):
        found = re.search(r"\b" + name + r": ([^,)]+)", nodes.get(node, ""))
        return found.group(1) if found else None

    def scopes(node):
        chain = []
        while node and nodes[node].startswith("!DILexicalBlock"):
            chain.append(field(node, "line"))
            node = field(node, "scope")
        return tuple(chain)

    found = {}
    for match in re.finditer(r"^define [^\n]*?@([\w.$]+)\(.*?^}", ir, re.M | re.S):
        name = match.group(1).split("__")[0]
        if name not in names:
            continue
        body = match.group(0)
        variables = sorted(
            (field(v, "name"), field(v, "arg") or "", field(v, "line"), scopes(field(v, "scope")))
            for v in re.findall(r"#dbg_declare\([^,]+, (![0-9]+)", body))
        lines = {field(n, "line") for n in re.findall(r"^  [^\n]*!dbg (![0-9]+)", body, re.M)
                 if nodes.get(n, "").startswith("!DILocation")}
        found[name] = (variables, lines)
    return found


@harness_test(suite="pir", reads=["tests/test_800_pir_debug.psm"])
def run_pir_debug_test():
    """A debug build under `--pir-emit`: the same answers as the walk's, and for every
    function of the fixture the walk's variables, scopes and lines."""
    print(f"\n{BLUE}--- Running pir_debug ---{RESET}")
    names = {"pick", "classify", "shadow", "owned", "early", "sum", "main", "check"}
    source = str(TEST_DIR / "test_800_pir_debug.psm")
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-debug-") as tmp:
        exe = Path(tmp) / ("debug" + exe_suffix)
        for flags in (["--pir-emit"], ["-g", "--pir-emit"], ["--debug", "--pir-emit"],
                      ["--debug", "-g", "--pir-emit"]):
            built = run_command([str(PRISMIO_EXE), "build", source, *flags, "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{flags} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
            if ran.returncode != 0 or "PASS: debug under pir-emit" not in (ran.stdout or ""):
                problems.append(f"{flags} exited {ran.returncode}: {elide_middle(ran.stdout or '')}")
        metadata = {}
        for tag, flags in (("walk", ["-g", "--no-pir-emit"]), ("pir", ["-g", "--pir-emit", "--pir-coverage"])):
            out = Path(tmp) / f"{tag}.ll"
            built = run_command([str(PRISMIO_EXE), "build", source, *flags, "-o", str(out)])
            if built.returncode != 0:
                problems.append(f"{tag} did not build: {elide_middle(built.stderr or '')}")
                continue
            metadata[tag] = _debug_metadata(out.read_text(encoding="utf-8"), names)
            if tag == "pir":
                lowered = set(re.findall(r"^pir lowered: (\w+?)__", built.stdout or "", re.M))
                lowered |= set(re.findall(r"^pir lowered: (main)$", built.stdout or "", re.M))
                missing = names - lowered
                if missing:
                    problems.append(f"-g no longer lowers {sorted(missing)}, so nothing was compared")
        if len(metadata) == 2:
            for name in sorted(names):
                walk, pir = metadata["walk"].get(name), metadata["pir"].get(name)
                if walk is None or pir is None:
                    problems.append(f"{name} has no debug metadata")
                elif walk[0] != pir[0]:
                    problems.append(f"{name}: variables differ: {walk[0]} against {pir[0]}")
                elif walk[1] != pir[1]:
                    problems.append(f"{name}: lines differ: {sorted(walk[1] ^ pir[1])}")
    if problems:
        print(f"{RED}[FAIL] pir debug{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir debug: variables, scopes and lines as the walk's{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_800_pir_debug.psm", "tests/test_801_pir_modes.psm"])
def run_pir_modes_test():
    """`--pir-emit` in the other build modes: the walk's output and traps at each
    optimisation level and with the checks on, the same test run, and a precompiled library
    emitted from PIR."""
    print(f"\n{BLUE}--- Running pir_modes ---{RESET}")
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    modes = str(TEST_DIR / "test_801_pir_modes.psm")
    with tempfile.TemporaryDirectory(prefix="prismio-pir-modes-") as tmp:
        exe = Path(tmp) / ("modes" + exe_suffix)

        def ran(args):
            done = subprocess.run([str(exe), *args], capture_output=True, text=True,
                                  encoding="utf-8", errors="replace")
            return done.returncode, done.stdout, done.stderr

        for flags in (["-O0"], ["-Oz"], ["--overflow-checks", "--contract-checks"],
                      ["--overflow-checks", "--contract-checks", "-g"],
                      ["--overflow-checks", "--contract-checks", "--debug"],
                      ["--strict-float", "--verify"]):
            outcomes = []
            for emit in (["--no-pir-emit"], ["--pir-emit"]):
                built = run_command([str(PRISMIO_EXE), "build", modes, *flags, *emit, "-o", str(exe)])
                if built.returncode != 0:
                    problems.append(f"{flags + emit} did not build: {elide_middle(built.stderr or '')}")
                    break
                results = [ran(["x"] * traps) for traps in range(5)]
                if "--verify" in flags:
                    # The ledger counts bytes, and a trap prints no ledger.
                    results = [(code, out, "0 violation(s)" in err) for code, out, err in results]
                outcomes.append(results)
            if len(outcomes) == 2 and outcomes[0] != outcomes[1]:
                problems.append(f"{flags} behaves differently: {outcomes[0]} against {outcomes[1]}")

        tests = [run_command([str(PRISMIO_EXE), "test", modes, *emit]) for emit in (["--no-pir-emit"], ["--pir-emit"])]
        for done in tests:
            if done.returncode != 0 or "1 passed, 0 failed" not in done.stdout:
                problems.append(f"prismio test: {elide_middle((done.stdout or '') + (done.stderr or ''))}")
        if tests[0].stdout != tests[1].stdout:
            problems.append(f"prismio test printed {tests[1].stdout!r} under --pir-emit")

        library = Path(tmp) / "shapes.psm"
        library.write_text(
            "import std.string\n\n"
            "public fn area(w: Int, h: Int) -> Int {\n    return w * h\n}\n\n"
            "public fn label(n: Int) -> String {\n"
            "    let s = \"a label long enough to allocate \".concat(n.toString())\n"
            "    return s\n}\n", encoding="utf-8")
        plib = Path(tmp) / "shapes.plib"
        emitted = run_command([str(PRISMIO_EXE), "build", str(library), "--emit", "plib", "--module",
                               "shapes", "--pir-emit", "--pir-coverage", "-o", str(plib)])
        if (emitted.returncode != 0 or not plib.exists()
                or not re.search(r"pir lowered: area", emitted.stdout or "")):
            problems.append(f"the library was not emitted from PIR: "
                            f"{elide_middle((emitted.stdout or '') + (emitted.stderr or ''))}")
    if problems:
        print(f"{RED}[FAIL] pir modes{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir modes: levels, checks and test builds as the walk's{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_820_pir_return_paths.psm",
                                  "tests/test_821_pir_remainder_forms.psm"])
def run_pir_remainder_forms_test():
    """Under `--pir-emit` a `%` takes a form at least as cheap as the walk gives it, and the
    return paths of an owned value leave the walk's ledger."""
    print(f"\n{BLUE}--- Running pir_remainder_forms ---{RESET}")
    problems = []
    counts = []
    ledgers = []
    exe = scratch() / ("returns" + (".exe" if platform.system() == "Windows" else ""))
    for emit in (["--no-pir-emit"], ["--pir-emit"]):
        ir = scratch() / "forms.ll"
        built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_821_pir_remainder_forms.psm"),
                             *emit, "-o", str(ir)])
        returns = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_820_pir_return_paths.psm"),
                               "--verify", *emit, "-o", str(exe)])
        if built.returncode != 0 or returns.returncode != 0:
            problems.append(f"{emit} did not build: "
                            f"{elide_middle((built.stderr or '') + (returns.stderr or ''))}")
            break
        text = ir.read_text(encoding="utf-8")
        forms = []
        for name in ("summed", "evaluated"):
            body = re.search(rf"^define [^\n]*@{name}__Int\(.*?^}}", text, re.M | re.S).group(0)
            forms.append((body.count(" srem "), body.count(" sub "), body.count("-1000000007")))
        counts.append(forms)
        ran = run_command([str(exe)])
        found = re.search(r"(\d+) allocated, (\d+) released, (\d+) leaked, (\d+) violation",
                          (ran.stdout or "") + (ran.stderr or ""))
        ledgers.append(found.groups() if found else None)
    # A form of PIR's may differ, but costs no more: divisions, subtractions, two-sided steps.
    if len(counts) == 2 and any(p > w for walk, pir in zip(*counts) for w, p in zip(walk, pir)):
        problems.append(f"remainders cost more: {counts[1]} against the walk's {counts[0]}")
    if len(ledgers) == 2 and (ledgers[0] is None or ledgers[0] != ledgers[1] or ledgers[0][3] != "0"):
        problems.append(f"the ledgers differ: {ledgers[0]} against {ledgers[1]}")
    if problems:
        print(f"{RED}[FAIL] pir remainder forms{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir remainder forms: as cheap as the walk's{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_822_pir_contents.psm", "tests/test_822_pir_contents.out",
                                  "tests/test_823_pir_index_bounds.psm"])
def run_pir_contents_test():
    """Under `--pir-emit`, what the facts claim of a list's elements and of an index leaves
    the answers and the failures what they are."""
    print(f"\n{BLUE}--- Running pir_contents ---{RESET}")
    problems = []
    exe = scratch() / ("facts" + (".exe" if platform.system() == "Windows" else ""))
    built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_822_pir_contents.psm"),
                         "--pir-emit", "-o", str(exe)])
    ran = run_command([str(exe)]) if built.returncode == 0 else built
    wanted = (TEST_DIR / "test_822_pir_contents.out").read_text(encoding="utf-8")
    if built.returncode != 0 or ran.returncode != 0 or ran.stdout.replace("\r\n", "\n") != wanted:
        problems.append(f"contents: {elide_middle((ran.stdout or '') + (ran.stderr or ''))}")
    bounds = TEST_DIR / "test_823_pir_index_bounds.psm"
    built = run_command([str(PRISMIO_EXE), "build", str(bounds), "--pir-emit", "-o", str(exe)])
    if built.returncode != 0:
        problems.append(f"bounds did not build: {elide_middle(built.stderr or '')}")
    else:
        for case, message in re.findall(r"^// expect-trap: (\S+) => (.+)$", bounds.read_text(encoding="utf-8"), re.M):
            ran = run_command([str(exe), case])
            if ran.returncode == 0 or message not in (ran.stderr or ""):
                problems.append(f"{case} did not stop with `{message}`: {elide_middle(ran.stderr or ran.stdout or '')}")
    if problems:
        print(f"{RED}[FAIL] pir contents{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir contents: answers and failures unchanged{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_824_pir_stored_values.psm",
                                  "tests/test_825_pir_nullable_pointers.psm",
                                  "tests/test_826_pir_copied_struct.psm",
                                  "tests/test_827_pir_optional_questions.psm"])
def run_pir_stored_values_test():
    """Under `--pir-emit` a stored literal or moved local leaves the answers and the ledger
    what they are."""
    print(f"\n{BLUE}--- Running pir_stored_values ---{RESET}")
    exe = scratch() / ("stored" + (".exe" if platform.system() == "Windows" else ""))
    for name in ("test_824_pir_stored_values.psm", "test_825_pir_nullable_pointers.psm",
                 "test_826_pir_copied_struct.psm", "test_827_pir_optional_questions.psm"):
        said = []
        for emit in (["--no-pir-emit"], ["--pir-emit"]):
            built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / name), "--verify", *emit, "-o", str(exe)])
            ran = run_command([str(exe)]) if built.returncode == 0 else built
            ledger = re.search(r"(\d+) allocated, (\d+) released, (\d+) leaked, (\d+) violation",
                               (ran.stdout or "") + (ran.stderr or ""))
            said.append((ran.returncode, [x for x in (ran.stdout or "").splitlines() if not x.startswith("aif-")],
                         ledger.groups() if ledger else None))
        if said[0] != said[1] or said[0][2] is None or said[0][2][3] != "0":
            print(f"{RED}[FAIL] pir stored values: {name}: {said[0]} against {said[1]}{RESET}")
            return False
    print(f"{GREEN}[PASS] pir stored values: answers and ledger unchanged{RESET}")
    return True


# Shapes only the statements' walk emitted until 2026-12-28: each was a compile error
# once a function PIR cannot lower became one.
_PIR_LAST_SHAPES = (
    # A name assigned a literal in an arm of a value `if`, where the function keeps names.
    ("literal arms", "0000100", """import std.io
import std.string
import std.mem

private extern fn snprintf(buf: Usize, size: Usize, fmt: String borrow, ...) -> Int

fn main() -> Int {
    let buf = Buffer.new(32)
    let radix = 100
    let fmt = if (radix == 100) { "%07lld" }
              else if (radix == 120) { "%06llx" }
              else { "%07llo" }
    let n = snprintf(buf.address, 31 as Usize, fmt, 100 as I64)
    let mut out = Buffer.withCapacity(n)
    for i in 0..<n { out.push(buf.readU8(i)) }
    println(out.toString())
    return 0
}
"""),
    # `??` over a call that may answer part of its argument (KNOWN_ISSUES: it leaks).
    ("a view through `??`", "roof", """import std.io

struct Reading { sensor: String }

fn first(readings: Vec<Reading>) -> String? {
    if (readings.isEmpty) { return none }
    return readings[0].sensor
}

fn main() -> Int {
    let mut readings: Vec<Reading> = []
    readings.push(Reading { sensor: "roof" })
    println(first(readings) ?? "no readings")
    return 0
}
"""),
)


@harness_test(suite="pir", reads=[])
def run_pir_last_shapes_test():
    """Shapes PIR was the last to lower: each builds, answers and has no violation."""
    print(f"\n{BLUE}--- Running pir_last_shapes ---{RESET}")
    exe = scratch() / ("shapes" + (".exe" if platform.system() == "Windows" else ""))
    source = scratch() / "shapes.psm"
    for name, want, program in _PIR_LAST_SHAPES:
        source.write_text(program, encoding="utf-8")
        built = run_command([str(PRISMIO_EXE), "build", str(source), "--verify", "-o", str(exe)])
        ran = run_command([str(exe)]) if built.returncode == 0 else built
        output = (ran.stdout or "") + (ran.stderr or "")
        if want not in (ran.stdout or "") or " 0 violation(s)" not in output:
            print(f"{RED}[FAIL] pir last shapes: {name}: {elide_middle(output)}{RESET}")
            return False
    print(f"{GREEN}[PASS] pir last shapes: both build and answer{RESET}")
    return True
