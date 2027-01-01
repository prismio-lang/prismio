"""The `pir` suite's harness tests (the design record, section 4; see tools/testkit/__init__.py)."""
import itertools
import os
import platform
import re
import subprocess
import tempfile
from pathlib import Path

from harness.common import *


@harness_test(suite="pir")
def run_pir_plan_test():
    """The PIR plan, the default build: moves at last use (docs/spec/PIR.md §20, P2) and drops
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
        ("test_407_drops_declined.psm", "PASS: drops declined", 53),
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
    """What each function does with its parameters (docs/spec/PIR.md §10.1a, pir.signatures): one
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
        section = itertools.takewhile(lambda line: line.startswith("    "),
                                      out.split("  signatures:\n", 1)[1].splitlines())
        got = [line.strip() for line in section]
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
    """Ownership settlement at pass-through calls (docs/spec/PIR.md §7.5, §10.1a, pir.settle):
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
        for label, flags, want in (("plan", [], " 13 allocated, 7 released, 6 leaked, 0 violation(s)"),):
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
        ("test_452_string_binding_held.psm", " 46 allocated, 46 released, 0 leaked, 0 violation(s)"),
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
def run_pir_ends_test():
    """A view given to a `sink` parameter that keeps it has two owners (docs/spec/PIR.md §7.8):
    `--pir-coverage` reports the line and the build accepts it. What is read after a release is
    refused, which neg_884_read_after_release holds; here, that `check` refuses it as `build` does."""
    print(f"\n{BLUE}--- Running pir_ends ---{RESET}")
    shared = """struct D { xs: Vec<Int> }
fn main() -> Int {
    let d = D { xs: [1, 2] }
    let t = (d.xs, d.xs)
    return t.0[0] - 1
}
"""
    late = """struct D { xs: Vec<Int> }
fn gone(sink d: D) { drop(d) }
fn main() -> Int {
    let d = D { xs: [1, 2] }
    let xs = d.xs
    gone(d)
    return xs[0] - 1
}
"""
    problems = []
    source = scratch() / "ends.psm"
    source.write_text(shared, encoding="utf-8")
    reported = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-coverage", "-o", str(scratch() / "ends.ll")])
    lines = re.findall(r"^    two owners .*?ends\.psm:(\d+): ", reported.stdout or "", re.M)
    if reported.returncode != 0 or set(lines) != {"4"}:
        problems.append(f"two owners on {lines}: {elide_middle((reported.stdout or '') + (reported.stderr or ''))}")
    source.write_text(late, encoding="utf-8")
    for command in (["check", str(source)], ["build", str(source), "-o", str(scratch() / "ends.ll")]):
        refused = run_command([str(PRISMIO_EXE), *command])
        said = (refused.stdout or "") + (refused.stderr or "")
        wanted = ("error[P4145]: `xs` is used after it was released", "ends.psm:7:", "`gone` releases `d` here", "ends.psm:6:")
        if refused.returncode == 0 or any(part not in said for part in wanted):
            problems.append(f"{command[0]} did not name the use and the release: {elide_middle(said)}")
    if problems:
        print(f"{RED}[FAIL] pir ends{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir ends: two owners reported, a read after a release refused everywhere{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_leaks_test():
    """The leaks the compiler lists (`--pir-coverage`, pir.leaks) against the ones a run has
    (`--verify`), over docs/pir_impact/leak_shapes: each block a shape leaks was made on, or called
    from, a listed line, and a shape that leaks nothing lists nothing."""
    print(f"\n{BLUE}--- Running pir_leaks ---{RESET}")
    problems = []
    leaking = clean = 0
    for source in sorted((PROJECT_ROOT / "docs" / "pir_impact" / "leak_shapes").glob("*.psm")):
        # A `sink` argument through a `dyn` object is refused (P1169, docs/KNOWN_ISSUES.md).
        program = scratch() / source.stem
        built = run_command([str(PRISMIO_EXE), "build", str(source), "--verify", "-o", str(program)])
        listing = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-coverage", "-o", f"{program}.ll"])
        if built.returncode != 0 or listing.returncode != 0:
            problems.append(f"{source.stem} did not build: {elide_middle((built.stderr or '') + (listing.stderr or ''))}")
            continue
        ran = run_command([str(program)])
        said = (ran.stdout or "") + (ran.stderr or "")
        ledger = re.search(r"aif-verify: .* (\d+) leaked, 0 violation", said)
        listed = set(re.findall(r"^    LEAK \S+\.psm:(\d+): ", listing.stdout or "", re.M))
        blocks = re.findall(r"^aif-leak: (\d+) block\(s\).*", said, re.M)
        places = [set(re.findall(r"\.psm:(\d+) in ", line)) for line in re.findall(r"^aif-leak: .*", said, re.M)]
        if ledger is None or sum(map(int, blocks)) != int(ledger.group(1)):
            problems.append(f"{source.stem}: the lines do not add up to the ledger: {elide_middle(said)}")
        elif any(not at & listed for at in places) or (listed and not places):
            problems.append(f"{source.stem}: listed {sorted(listed)}, leaked {[sorted(at) for at in places]}")
        elif places and source.stem[:2] in PIR_RELEASED:
            problems.append(f"{source.stem}: {ledger.group(1)} leaked, and PIR releases what it makes")
        leaking += bool(places)
        clean += not places
    if not problems and (leaking == 0 or clean == 0):
        problems.append(f"{leaking} shapes leak and {clean} do not: nothing was compared")
    if problems:
        print(f"{RED}[FAIL] pir leaks{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir leaks: {leaking} leaking shapes listed, {clean} clean ones not{RESET}")
    return True


# Shapes that leaked until PIR released what codegen does not (pir.objects).
PIR_RELEASED = ("01", "02", "03", "04", "05", "06", "07", "09", "10", "14", "15", "18")
# Shapes PIR ends a value of and nothing releases yet, and those nothing is left to end in.
PIR_ENDS_GAIN = ("16",)
PIR_ENDS_CONTROL = PIR_RELEASED + ("08", "17", "19", "20")
# Each once had an end PIR placed before a use: in an arm of a parameter's, after a `spawn`'s call, for one
# Vec given twice as `inout`, for what a store displaced, for the `b` of `a ?? b`.
PIR_ENDS_RUN = ("test_100_reuse_token", "test_127_enum_null_variant", "test_130_list_alias_scopes",
                "test_157_shared_container_elements", "test_267_none_coalescing", "test_321_field_store_parks",
                "test_539_counted_element_arguments", "test_606_reassigned_after_spawn", "test_701_handed_back_parameter",
                "test_829_pir_counted_element_read", "test_858_pir_base_before_index", "test_859_pir_arm_reuse")


@harness_test(suite="pir")
def run_pir_elaborate_test():
    """Where PIR ends every owned value (pir.elaborate), in shadow: each release codegen emits is one PIR
    places too, PIR also ends what the leak shapes leak, and a run that applies those ends
    (`--pir-run --pir-coverage`) uses nothing after its end and ends nothing twice."""
    print(f"\n{BLUE}--- Running pir_elaborate ---{RESET}")
    problems = []
    # A `sink` argument through a `dyn` object is refused (P1169, docs/KNOWN_ISSUES.md).
    shapes = [shape for shape in sorted((PROJECT_ROOT / "docs" / "pir_impact" / "leak_shapes").glob("*.psm"))]
    fixtures = [PROJECT_ROOT / "tests" / f"{name}.psm" for name in PIR_ENDS_RUN]
    releases = ended = 0
    for source in shapes + fixtures:
        program = scratch() / source.stem
        listing = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-coverage", "-o", f"{program}.ll"])
        said = listing.stdout or ""
        counted = re.search(r"^pir shadow: releases (\d+), .*not placed (\d+), ", said, re.M)
        if listing.returncode != 0 or counted is None:
            problems.append(f"{source.stem} has no comparison: {elide_middle(said + (listing.stderr or ''))}")
            continue
        releases += int(counted.group(1))
        if counted.group(2) != "0":
            problems.append(f"{source.stem}: " + "; ".join(re.findall(r"^    UNPLACED (.*)", said, re.M)[:3]))
        gains = len(re.findall(r"^    GAIN ", said, re.M))
        if source.stem[:2] in PIR_ENDS_GAIN and gains == 0:
            problems.append(f"{source.stem}: PIR ends nothing that codegen leaks")
        if source.stem[:2] in PIR_ENDS_CONTROL and gains != 0:
            problems.append(f"{source.stem}: {gains} ends of what codegen releases already")

        live = []
        for more in ([], ["--pir-coverage"]):
            ran = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-run", "-o", str(program), *more])
            text = (ran.stdout or "") + (ran.stderr or "")
            if "pir violation" in text:
                problems.append(f"{source.stem}: " + re.search(r"pir violation: .*", text).group(0))
            left = re.search(r"^pir leaks: (\d+) object", text, re.M)
            live.append((ran.returncode, int(left.group(1)) if left else 0))
        if live[0][0] != live[1][0]:
            problems.append(f"{source.stem}: status {live[0][0]} without its ends, {live[1][0]} with them")
        ended += live[0][1] - live[1][1]
    if not problems and (releases == 0 or ended <= 0):
        problems.append(f"{releases} releases compared and {ended} objects ended: nothing was checked")
    if problems:
        print(f"{RED}[FAIL] pir elaborate{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir elaborate: {releases} releases placed by PIR too, {ended} objects ended in a run{RESET}")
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
                  "tests/pir_emit_forms.psm", "tests/walk_answers.json"])
def run_pir_emit_test():
    """docs/spec/PIR.md, P9: the number functions are lowered, and print and trap as recorded, with
    and without overflow checks.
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
            exe = scratch() / ("pir_emit" + exe_suffix)
            built = run_command([str(PRISMIO_EXE), "build", source, *checks, "--pir-coverage", "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{name} {checks} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            # The library's functions are counted with the program's.
            found = re.search(r"pir emit: (\d+) function", built.stdout or "")
            if not found or int(found.group(1)) < lowered:
                problems.append(f"{name} {checks} did not lower {lowered} functions: "
                                f"{elide_middle(built.stdout or '')}")
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                                 errors="replace")
            check_walk_answer(f"emit {name} {checks}", (ran.returncode, ran.stdout, ran.stderr), problems)
            if "division by zero" not in ran.stderr:
                problems.append(f"{name} {checks}: the last call did not trap")
            cleanup_files(exe)
    if problems:
        print(f"{RED}[FAIL] pir_emit{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] the lowered functions answer as recorded{RESET}")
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


@harness_test(suite="pir", reads=["tests/" + name for name in _PIR_MEMORY_FIXTURES] + ["tests/walk_answers.json"])
def run_pir_emit_memory_test():
    """Functions that release nothing: externs, `Void`, builtins and reads and writes through
    borrowed values. Each named function is lowered, and each run prints and ends as recorded,
    with and without overflow checks.
    """
    print(f"\n{BLUE}--- Running pir_emit_memory ---{RESET}")
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    problems = []
    for name, (functions, cases) in _PIR_MEMORY_FIXTURES.items():
        source = str(TEST_DIR / name)
        for checks in ([], ["--overflow-checks"]):
            exe = scratch() / ("pir_memory" + exe_suffix)
            built = run_command([str(PRISMIO_EXE), "build", source, *checks, "--pir-coverage", "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{name} {checks} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            said = set((built.stdout or "").splitlines())
            for function in functions:
                if f"pir lowered: {function}" not in said:
                    problems.append(f"{name} {checks}: {function} was not lowered")
            outputs = []
            for args in cases:
                ran = subprocess.run([str(exe), *args], capture_output=True, text=True,
                                     encoding="utf-8", errors="replace")
                outputs.append((ran.returncode, ran.stdout, ran.stderr))
            check_walk_answer(f"memory {name} {checks}", outputs, problems)
            cleanup_files(exe)
    if problems:
        print(f"{RED}[FAIL] pir_emit_memory{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] the lowered functions answer as recorded{RESET}")
    return True

@harness_test(suite="pir")
def run_pir_emit_owned_test():
    """`--pir-emit` over functions that own memory (docs/spec/PIR.md, P9, pir.lower_owned).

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
            built = run_command([str(PRISMIO_EXE), "build", source, *checks, "--pir-coverage", "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{name} {checks} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            said = (built.stdout or "").splitlines()
            for function in lowered:
                if f"pir lowered: {function}" not in said:
                    why = [line for line in said if line.startswith(f"pir refused: {function}:")]
                    problems.append(f"{name}: {function} was not lowered {why}")
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                                 errors="replace")
            text = (ran.stdout or "") + (ran.stderr or "")
            counted = re.search(r"(\d+) allocated, (\d+) released", text)
            ledger = counted.groups() if checks and counted else None
            check_walk_answer(f"owned {name} {checks}", (ran.returncode, ran.stdout, ledger), problems)
            if ran.returncode != 0:
                problems.append(f"{name} {checks} exited {ran.returncode}: {elide_middle(text)}")
            elif checks and (" 0 leaked," not in text or " 0 violation(s)" not in text or ledger[0] == "0"):
                problems.append(f"{name} is not clean under the ledger: {elide_middle(text)}")
            cleanup_files(exe)
    if problems:
        print(f"{RED}[FAIL] pir_emit_owned{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] owned functions release all they own{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_emit_facts_named_test():
    """Range facts in functions that keep names (docs/spec/PIR.md, P9, pir.facts_ranges).

    Each function of test_784 adds its own constant. An addition that can wrap must carry no
    `nsw`, one the facts bound must, and both builds print the same.
    """
    print(f"\n{BLUE}--- Running pir_emit_facts_named ---{RESET}")
    source = TEST_DIR / "test_784_pir_facts_named.psm"
    ir = scratch() / "facts_named.ll"
    exe = scratch() / ("facts_named" + (".exe" if platform.system() == "Windows" else ""))
    built = run_command([str(PRISMIO_EXE), "build", str(source), "--pir-coverage", "-o", str(ir)])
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
    built = run_command([str(PRISMIO_EXE), "build", str(source), "-o", str(exe)])
    if built.returncode != 0:
        problems.append(f"did not build: {elide_middle((built.stderr or ''))}")
    else:
        ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        check_walk_answer("facts named", (ran.returncode, ran.stdout), problems)
        cleanup_files(exe)
    if problems:
        print(f"{RED}[FAIL] pir_emit_facts_named{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] facts in functions that keep names mark only what cannot wrap{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_emit_versions_test():
    """Loops that read and write collections (docs/spec/PIR.md, P9).

    Codegen builds each with its guards and versions and takes the body from PIR's steps.
    Each named function is lowered, and output, exit and ledger are as recorded, with and
    without overflow checks, up to and including a subscript out of range.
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
        built = run_command([str(PRISMIO_EXE), "build", source, *checks, "--pir-coverage", "-o", str(exe)])
        if built.returncode != 0:
            problems.append(f"{checks} did not build: "
                            f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
            continue
        said = (built.stdout or "").splitlines()
        for function in lowered:
            if f"pir lowered: {function}" not in said:
                why = [line for line in said if line.startswith(f"pir refused: {function}:")]
                problems.append(f"{function} was not lowered {why}")
        outputs = []
        for args in ([], ["40"], ["41"]):
            ran = subprocess.run([str(exe), *args], capture_output=True, text=True,
                                 encoding="utf-8", errors="replace")
            ledger = re.search(r"aif-verify: (\d+ allocated.*)", ran.stderr or "")
            outputs.append((ran.returncode, ran.stdout, ledger.group(1) if ledger else None))
        cleanup_files(exe)
        check_walk_answer(f"versions {checks}", outputs, problems)
        # Only a `limit` past the end may fail: the plain run reaches its `return`.
        if outputs[0][0] != 0:
            problems.append(f"{checks}: the run without arguments failed with {outputs[0][0]}")
        # `held` makes a string an iteration, up to its `break`, and releases each one.
        if checks == ["--verify"]:
            counted = re.match(r"(\d+) allocated", outputs[0][2] or "")
            if counted is None or int(counted.group(1)) < 16 or " 0 leaked, 0 violation" not in outputs[0][2]:
                problems.append(f"the ledger does not count the loop's strings: {outputs[0][2]}")
    if problems:
        print(f"{RED}[FAIL] pir_emit_versions{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] versioned loops over PIR bodies behave as the walk's{RESET}")
    return True


@harness_test(suite="pir")
def run_pir_emit_covered_match_test():
    """A `match` that covers its enum has no way past its arms (docs/spec/PIR.md, P9).

    The result's slot is stored only in the arms, so a fall-through edge would read it unset.
    That edge is `unreachable`.
    """
    print(f"\n{BLUE}--- Running pir_emit_covered_match ---{RESET}")
    out = scratch() / "pir_covered_match.ll"
    source = str(TEST_DIR / "test_170_match_switch.psm")
    built = run_command([str(PRISMIO_EXE), "build", source, "--pir-coverage", "-o", str(out)])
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
def run_leak_fixtures_test():
    """The fixtures for two leaks the statements' walk had end with nothing live.
    """
    print(f"\n{BLUE}--- Running leak_fixtures ---{RESET}")
    exe = scratch() / ("walk_leak" + (".exe" if platform.system() == "Windows" else ""))
    problems = []
    for name in ("test_643_return_lends_temporary.psm", "test_647_return_views_local.psm"):
        built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / name), "--verify", "-o", str(exe)])
        if built.returncode != 0:
            problems.append(f"{name} did not build: {elide_middle((built.stdout or '') + (built.stderr or ''))}")
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        text = (ran.stdout or "") + (ran.stderr or "")
        if ran.returncode != 0 or " 0 leaked," not in text or " 0 violation(s)" not in text:
            problems.append(f"{name} exited {ran.returncode}: {elide_middle(text)}")
        cleanup_files(exe)
    if problems:
        print(f"{RED}[FAIL] leak_fixtures{RESET}")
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
        found[name] = (variables, sorted(lines))
    return found


@harness_test(suite="pir", reads=["tests/test_800_pir_debug.psm", "tests/walk_answers.json"])
def run_pir_debug_test():
    """A debug build: the fixture's answers, and for every function of it the recorded
    variables, scopes and lines."""
    print(f"\n{BLUE}--- Running pir_debug ---{RESET}")
    names = {"pick", "classify", "shadow", "owned", "early", "sum", "main", "check"}
    source = str(TEST_DIR / "test_800_pir_debug.psm")
    problems = []
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    with tempfile.TemporaryDirectory(prefix="prismio-pir-debug-") as tmp:
        exe = Path(tmp) / ("debug" + exe_suffix)
        for flags in ([], ["-g"], ["--debug"], ["--debug", "-g"]):
            built = run_command([str(PRISMIO_EXE), "build", source, *flags, "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{flags} did not build: "
                                f"{elide_middle((built.stdout or '') + (built.stderr or ''))}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
            if ran.returncode != 0 or "PASS: debug under pir-emit" not in (ran.stdout or ""):
                problems.append(f"{flags} exited {ran.returncode}: {elide_middle(ran.stdout or '')}")
        out = Path(tmp) / "debug.ll"
        built = run_command([str(PRISMIO_EXE), "build", source, "-g", "-o", str(out)])
        if built.returncode != 0:
            problems.append(f"-g did not build: {elide_middle(built.stderr or '')}")
        else:
            metadata = as_recorded(_debug_metadata(out.read_text(encoding="utf-8"), names))
            recorded = walk_answer("debug metadata")
            for name in sorted(names):
                got, want = metadata.get(name), recorded.get(name)
                if got is None or want is None:
                    problems.append(f"{name} has no debug metadata")
                elif got[0] != want[0]:
                    problems.append(f"{name}: variables differ: {want[0]} became {got[0]}")
                elif set(got[1]) != set(want[1]):
                    problems.append(f"{name}: lines differ: {sorted(set(want[1]) ^ set(got[1]))}")
    if problems:
        print(f"{RED}[FAIL] pir debug{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir debug: variables, scopes and lines as recorded{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_801_pir_modes.psm", "tests/walk_answers.json"])
def run_pir_modes_test():
    """The other build modes: the recorded output and traps at each optimisation level and
    with the checks on, the recorded test run, and a precompiled library emitted from PIR."""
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
            built = run_command([str(PRISMIO_EXE), "build", modes, *flags, "-o", str(exe)])
            if built.returncode != 0:
                problems.append(f"{flags} did not build: {elide_middle(built.stderr or '')}")
                continue
            results = [ran(["x"] * traps) for traps in range(5)]
            if "--verify" in flags:
                # The ledger counts bytes, and a trap prints no ledger.
                results = [(code, out, "0 violation(s)" in err) for code, out, err in results]
            check_walk_answer(f"modes {flags}", results, problems)

        done = run_command([str(PRISMIO_EXE), "test", modes])
        if done.returncode != 0 or "1 passed, 0 failed" not in done.stdout:
            problems.append(f"prismio test: {elide_middle((done.stdout or '') + (done.stderr or ''))}")
        check_walk_answer("modes test", done.stdout, problems)

        library = Path(tmp) / "shapes.psm"
        library.write_text(
            "import std.string\n\n"
            "public fn area(w: Int, h: Int) -> Int {\n    return w * h\n}\n\n"
            "public fn label(n: Int) -> String {\n"
            "    let s = \"a label long enough to allocate \".concat(n.toString())\n"
            "    return s\n}\n", encoding="utf-8")
        plib = Path(tmp) / "shapes.plib"
        emitted = run_command([str(PRISMIO_EXE), "build", str(library), "--emit", "plib", "--module",
                               "shapes", "--pir-coverage", "-o", str(plib)])
        if (emitted.returncode != 0 or not plib.exists()
                or not re.search(r"pir lowered: area", emitted.stdout or "")):
            problems.append(f"the library was not emitted from PIR: "
                            f"{elide_middle((emitted.stdout or '') + (emitted.stderr or ''))}")
    if problems:
        print(f"{RED}[FAIL] pir modes{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir modes: levels, checks and test builds as recorded{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_820_pir_return_paths.psm",
                                  "tests/test_821_pir_remainder_forms.psm", "tests/walk_answers.json"])
def run_pir_remainder_forms_test():
    """A `%` takes a form at least as cheap as the one recorded, and the return paths of an
    owned value leave the recorded ledger."""
    print(f"\n{BLUE}--- Running pir_remainder_forms ---{RESET}")
    problems = []
    exe = scratch() / ("returns" + (".exe" if platform.system() == "Windows" else ""))
    ir = scratch() / "forms.ll"
    built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_821_pir_remainder_forms.psm"),
                         "-o", str(ir)])
    returns = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_820_pir_return_paths.psm"),
                           "--verify", "-o", str(exe)])
    if built.returncode != 0 or returns.returncode != 0:
        problems.append(f"did not build: {elide_middle((built.stderr or '') + (returns.stderr or ''))}")
    else:
        text = ir.read_text(encoding="utf-8")
        forms = []
        for name in ("summed", "evaluated"):
            body = re.search(rf"^define [^\n]*@{name}__Int\(.*?^}}", text, re.M | re.S).group(0)
            forms.append((body.count(" srem "), body.count(" sub "), body.count("-1000000007")))
        # A form may differ, but costs no more: divisions, subtractions, two-sided steps.
        ceiling = walk_answer("remainder forms")
        if any(now > was for counted, limit in zip(forms, ceiling) for now, was in zip(counted, limit)):
            problems.append(f"remainders cost more: {forms} against {ceiling}")
        ran = run_command([str(exe)])
        found = re.search(r"(\d+) allocated, (\d+) released, (\d+) leaked, (\d+) violation",
                          (ran.stdout or "") + (ran.stderr or ""))
        ledger = found.groups() if found else None
        check_walk_answer("return paths ledger", ledger, problems)
        if ledger is None or ledger[3] != "0":
            problems.append(f"the ledger has violations: {ledger}")
    if problems:
        print(f"{RED}[FAIL] pir remainder forms{RESET}")
        for problem in problems:
            print(f"  {problem}")
        return False
    print(f"{GREEN}[PASS] pir remainder forms: as cheap as recorded{RESET}")
    return True


@harness_test(suite="pir", reads=["tests/test_822_pir_contents.psm", "tests/test_822_pir_contents.out",
                                  "tests/test_823_pir_index_bounds.psm"])
def run_pir_contents_test():
    """What the facts claim of a list's elements and of an index leaves the answers and the
    failures what they are."""
    print(f"\n{BLUE}--- Running pir_contents ---{RESET}")
    problems = []
    exe = scratch() / ("facts" + (".exe" if platform.system() == "Windows" else ""))
    built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / "test_822_pir_contents.psm"),
                         "-o", str(exe)])
    ran = run_command([str(exe)]) if built.returncode == 0 else built
    wanted = (TEST_DIR / "test_822_pir_contents.out").read_text(encoding="utf-8")
    if built.returncode != 0 or ran.returncode != 0 or ran.stdout.replace("\r\n", "\n") != wanted:
        problems.append(f"contents: {elide_middle((ran.stdout or '') + (ran.stderr or ''))}")
    bounds = TEST_DIR / "test_823_pir_index_bounds.psm"
    built = run_command([str(PRISMIO_EXE), "build", str(bounds), "-o", str(exe)])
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


@harness_test(suite="pir", reads=["tests/walk_answers.json", "tests/test_824_pir_stored_values.psm",
                                  "tests/test_825_pir_nullable_pointers.psm",
                                  "tests/test_826_pir_copied_struct.psm",
                                  "tests/test_827_pir_optional_questions.psm"])
def run_pir_stored_values_test():
    """A stored literal or moved local leaves the recorded answers and ledger."""
    print(f"\n{BLUE}--- Running pir_stored_values ---{RESET}")
    exe = scratch() / ("stored" + (".exe" if platform.system() == "Windows" else ""))
    for name in ("test_824_pir_stored_values.psm", "test_825_pir_nullable_pointers.psm",
                 "test_826_pir_copied_struct.psm", "test_827_pir_optional_questions.psm"):
        built = run_command([str(PRISMIO_EXE), "build", str(TEST_DIR / name), "--verify", "-o", str(exe)])
        ran = run_command([str(exe)]) if built.returncode == 0 else built
        ledger = re.search(r"(\d+) allocated, (\d+) released, (\d+) leaked, (\d+) violation",
                           (ran.stdout or "") + (ran.stderr or ""))
        said = (ran.returncode, [x for x in (ran.stdout or "").splitlines() if not x.startswith("aif-")],
                ledger.groups() if ledger else None)
        problems = []
        check_walk_answer(f"stored {name}", said, problems)
        if problems or said[2] is None or said[2][3] != "0":
            print(f"{RED}[FAIL] pir stored values: {said} {problems}{RESET}")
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
