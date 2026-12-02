# Budget plan: `binaryBudget` (strict and auto) and `memoryBudget`

**Planned for v0.4.0.** Not part of v0.3.0.

Size limits a target declares and the toolchain checks. With `auto`, `binaryBudget` also *steers
the optimizer*: it builds the fastest program that still fits, by optimizing hot functions for
speed and the rest for size. Depends on `docs/UMS_PLAN.md` §5 (calls as values, v0.4.0) and §2
(built-in enums). Decided 2026-11-30 with the maintainer.

Prior art, so the claim is accurate: Angular and webpack have size budgets that only fail a build;
embedded linkers fail when a flash region overflows; research has autotuned compilers toward a
size goal (iterative compilation, OpenTuner, CompilerGym, MLGO's size-trained inliner). No
mainstream language toolchain chooses optimization per function to meet a declared size budget.

## 1. Surface

```ums
targets {
    executable("prismio") {
        binaryBudget = Budget(64, MB, auto)
        memoryBudget = Budget(512, MiB)
    }
}
```

- **Only inside `executable(...)`.** On `test(...)`, a future `library(...)`, or anywhere else it
  is `UMS2801`.
- **Purpose-named properties only.** A property called `budget` is an unknown key, with a note
  naming the two real ones.
- Each property at most once per target (`UMS2802`).

### 1.1 `Budget(value, unit, mode)`

- A built-in value constructor, not a user type. Two or three positional arguments (`UMS2803`).
- `value`: a positive integer literal or a `const` that resolves to one. 0, negatives, floats and
  strings are `UMS2804`. No fractional values, so `Budget(1.5, MB)` is refused with "write
  `Budget(1500, KB)`".
- `unit`: a `SizeUnit`, written `SizeUnit.MB` or bare `MB`. The bare form resolves because the
  second argument of `Budget` expects a `SizeUnit` (UMS_PLAN §2.2). A string `"MB"` is `UMS2805`,
  so a typo cannot get through as a string.
- `mode`: a `BudgetMode`, `strict` (the default) or `auto`, bare or qualified. **`auto` is for
  `binaryBudget` only**; on `memoryBudget` it is `UMS2807` ("auto adjusts code size; a memory
  budget is a limit only").
- Why a constructor and not `64MiB`: decided by the maintainer. The unit is a checked enum value
  in its own argument, never a suffix the lexer has to split off a number.

### 1.2 `SizeUnit`

| Variant | Bytes | |
|---|---|---|
| `B` | 1 | |
| `KB` | 1,000 | decimal |
| `MB` | 1,000,000 | decimal |
| `GB` | 1,000,000,000 | decimal |
| `KiB` | 1,024 | binary |
| `MiB` | 1,048,576 | binary |
| `GiB` | 1,073,741,824 | binary |

Units are case-sensitive: `mb` and `Mb` are `UMS2805` with "did you mean `MB` (10^6) or `MiB`
(2^20)?", because a near-miss between the two families is exactly what the enum exists to catch.

### 1.3 Arithmetic: 64-bit, checked

Prismio's `Int` is 32 bits, and `Budget(4, GiB)` is 2^32 bytes. The lowered model therefore keeps
the budget as **`value: Int` and `unit: SizeUnit`**, and computes bytes as `I64` only when
comparing. `value × unit` is checked against 2^53 (a limit no binary or heap reaches, and one a
JSON reader of the build trace reads exactly); above it is `UMS2806`. No step converts the byte
count back to `Int`.

## 2. `binaryBudget`, strict

### 2.1 When it is checked

- **In every profile whose `optimization` is not `none`** (decided: "release builds" means this,
  so a user profile like `releaseSize` is covered and `debug` never is). A budget in a `none`
  profile is not checked and not mentioned.
- *Assumed:* these profiles have `debugInfo = false` in practice. If one sets `debugInfo = true`,
  the budget is still checked against the file as written, and the error says debug info is in
  the file, since it can be most of it.

### 2.2 What is measured

- The **final file at the target's output path**, after the link and after every step the link
  includes: ad-hoc code signing on macOS arm64 (the signature is in the file), `/Brepro` on
  Windows. Before any `after { }` step runs.
- Its size on disk in bytes (`stat` size), not the sum of sections. That is the number a user's
  download, container image or flash part pays. `std.fs` has no file-size function today; the
  check needs one (a small `program_support.c` addition with its `std/` wrapper and contract).
- A target with `exportDynamic = true` is measured the same way; there is no exception.

### 2.3 Over budget

- **The build fails** (exit 1) with `UMS2810`, naming the target, the size, the budget and the
  amount over, in the unit the budget was written in and in bytes:

  ```
  error[UMS2810]: executable "prismio" is 71.3 MB, over its binaryBudget of 64 MB by 7.3 MB (11.4%)
    --> build.ums:52:24
     = note: 71,302,144 bytes; budget 64,000,000 bytes
     = help: `prismio build --profile release --size-report` lists what is largest
     = help: `Budget(64, MB, auto)` lets the compiler optimize to fit
  ```

- **The file stays** at the output path so it can be inspected; the build's result is a failure,
  and the next build checks again (no "passed" state is cached for an over-budget file).
- `after` steps do not run, and `run`/`test` do not start a program whose build failed.
- At ≥ 90% of the budget, warning `UMS2811`, so the limit is seen before it is hit.

## 3. `binaryBudget`, auto

### 3.1 What it promises

- **The profile's `optimization` is the goal; the budget is the constraint.** If the program
  built at that policy fits, `auto` does nothing more: one build, no search, no cost.
- Otherwise it produces **the fastest program it can find that fits**, where every function is
  built either *fast* (the profile's policy) or *small* (a size policy), and hot functions are the
  ones made fast.
- It never produces a file over the budget. If even `minSize` does not fit, the build fails with
  `UMS2810` and a note that `auto` tried every level.
- **It never changes what the program computes.** Only optimization choices move, and those are
  behaviour-preserving by construction (the same rule the workload profile follows, W4 in
  `src/driver/compile.psm`).

### 3.2 Stage A: step down the ladder

Build at the profile's policy; if over budget, rebuild one step down, and stop at the first level
that fits:

```
performance → balanced → size → minSize
```

`none` is not on the ladder: -O1 is often *larger* than -Os, so it is not a step toward smaller.
A profile whose policy is `balanced` starts there. A profile with `optimization = none` is never
checked (§2.1), so `auto` never runs in one.

The level that fits is the **base**. If the base is the profile's own policy, stop.

### 3.3 Stage B: spend the leftover on hot functions

The base fits with room to spare; the profile's policy did not fit at all. Stage B builds one
program between the two:

1. **One pipeline, mixed functions.** The module runs the profile policy's pipeline (O3 for
   `performance`, O2 for `balanced`). Functions to keep small are marked `optsize` (base `size`) or
   `optsize` + `minsize` (base `minSize`); the rest are left unmarked and optimized fully. This is
   the mechanism the size levels already use: today `mark_functions_for_size`
   (`runtime/llvm-api-backend.c:7957`) marks *every* function; `auto` marks a chosen subset.
2. **Cost of each function.** Stage A already built the program at both ends (the over-budget top
   level and the base). Each function's machine-code size in each object, read from the symbol
   table, gives its growth `Δsize` when made fast. A function inlined away in one build has no
   symbol; its size is counted in its callers, so the estimate is per surviving symbol.
3. **Benefit of each function: its hotness.** From the workload profile when the project has one
   (§3.4), otherwise a static estimate: LLVM's block-frequency analysis (loop depth and branch
   weights) summed per function, times its static call count from hot code. Functions tagged
   `@cold` are never made fast; `@inline(always)` and `@hot` are respected as today.
4. **Choose.** This is a knapsack: capacity = budget − base size, weight = `Δsize`, value =
   hotness. Greedy by `hotness / Δsize`, filling to 97% of the leftover (a margin for the
   non-additive effects below). Ties break by symbol name, so the choice is deterministic.
5. **Build and measure the real file.** Sizes do not add exactly: making a function fast changes
   its inlining, which changes its callers. If the result is over budget, drop the lowest-ratio
   choices covering the overshoot plus 1% and rebuild; at most two corrections, then fall back to
   the base, which is known to fit.

**Builds per search:** at most 4 (Stage A) + 3 (Stage B). The frontend runs once; each attempt is
optimization, codegen (already parallel) and link.

### 3.4 Hotness from the workload profile

The workload profile (`compile.psm`, W2/W4) today feeds only struct layout
(`aif_layout_select`). For `auto` it also records per-function call counts and per-loop trip
counts. The W2 fallback rule stays: a workload that fails falls back to the static estimate with a
warning, never fails the build. The output says which source was used:

```
auto: profile policy performance is 71.3 MB; base size is 41.2 MB
auto: 412 of 6,180 functions built fast (hotness from workload profile), 63.1 MB of 64 MB
```

### 3.5 Reuse: the search runs once

The decision is stored at `.prismio/build/<profile>/budget/<target>.plan`: the base level and the
list of fast functions, keyed by a hash of the optimized-IR input, the compiler identity, the
target triple, the budget and the hotness source. A later build with the same key builds once
with that plan and checks the size; a different key searches again. `prismio build --budget-search`
forces a new search. The file is build output, not committed.

### 3.6 Determinism

Same inputs and compiler, same binary: no timing, no randomness, no thread-order dependence
(sizes are read after codegen joins), ties by name. A workload profile is an input like a source
file. This keeps reproducible builds and this repository's fixpoint checks intact.

### 3.7 `--budget-report`

Prints the ladder results, the base, each function made fast with its `Δsize` and hotness, and
the final size. It is how a user checks the search spent the budget sensibly.

### 3.8 Shipping criterion

`auto` lands only if it measurably helps. On `benchmarks/hosted/`, for each program, set a budget
halfway between its `size` and `performance` builds: `auto` must be faster than plain `size` at
the median, with every result within budget, and the numbers go in the commit. If static hotness
alone does not clear that bar, `auto` ships requiring a workload profile and says so.

## 4. `--size-report`

`prismio build --size-report` prints, for each built executable, the file size and the largest
contributors: sections (`__text`, `__data`, `.rodata`, …) and the 20 largest symbols, demangled to
Prismio names where the symbol is a Prismio function, grouped by module and, once dependencies
build (REGISTRY_PLAN, v0.5.0), by package. Read from the linked file through the LLVM object API
the compiler already links, so it works for every target triple the compiler can build. `auto`
(§3.3 step 2) reads per-function sizes the same way.

## 5. `memoryBudget` (strict only)

The maintainer's rule: never pretend to enforce it. So it is accepted only where something
actually enforces it, and refused everywhere else with a diagnostic that says so.

### 5.1 Until a mechanism lands

`memoryBudget` parses and validates as §1.1, and then is `UMS2820` on every target:
"memoryBudget is not enforced yet on <triple>". An error, not a warning: a budget that silently
does nothing is the thing the rule forbids.

### 5.2 Hosted targets: a cap at the allocator seam

Every allocation a Prismio program receives goes through `rt_base_alloc`
(`runtime/prismio_runtime.h`), with the slab allocator behind it (`docs/ALLOCATOR_PLAN.md`). That
is one place that sees all Prismio heap, so a cap there is real enforcement:

- The budget is compiled into the program as a constant; the runtime keeps a live-bytes counter.
  The slab keeps no byte statistics today (`runtime/lang_runtime.c`), so the counter is new.
- **Count only what was counted.** A libc block may reach `rt_free` (CLAUDE.md), so `rt_free`
  decrements only for blocks the seam allocated: a slab block by its size class, a large block by
  a size header the seam writes. `rt_base_realloc` counts the difference.
- An allocation that would exceed it traps: `memoryBudget exceeded: 512 MiB live, request of N
  bytes` and the allocation site when the program has debug info.
- **What it covers is stated in the docs exactly:** Prismio heap through the seam. Not the stack,
  not libc allocations inside C code a target compiles (`native { }`), not `mmap` a program makes
  itself, not the binary's own pages. A budget is a limit on what Prismio allocates, not on RSS.
- **Cost:** none when no budget is set (the counter is compiled out). With a budget, measured on
  the allocation-heavy benchmarks (`benchmarks/hosted/`) before it lands, and recorded in the
  commit.
- Threads: the slab has a per-thread cache (`slab_tls`), so a shared atomic on every allocation
  would undo it. Each thread counts locally and moves bytes to the shared atomic counter in chunks
  of 64 KiB; the limit is checked when a chunk is taken. The cap can therefore be overshot by at
  most 64 KiB per thread, and the docs say so.

### 5.3 Freestanding targets: checked at link

A freestanding program's memory is fixed when it links: `.data` + `.bss` + the configured heap
region + the stack size. `memoryBudget` is checked against that sum after the link, like
`binaryBudget`, and fails the build the same way (`UMS2821`). This waits for the freestanding heap,
which is designed but not built. Once it and §5.2 exist, §5.1's error is left only for targets
neither covers.

## 6. Codes

`UMS2801` wrong place · `UMS2802` duplicate · `UMS2803` arity · `UMS2804` value · `UMS2805` unit ·
`UMS2806` too large · `UMS2807` `auto` on `memoryBudget` · `UMS2810` over budget · `UMS2811` near
budget · `UMS2812` `auto` fell back to the base after corrections (a note, not an error) ·
`UMS2820` memory not enforced · `UMS2821` freestanding memory over budget. (The `UMS28xx` range is
free, checked 2026-11-30.)

## 7. Order of work and effort (v0.4.0)

| Step | Work | Rough effort |
|---|---|---|
| 1 | UMS_PLAN §5 (calls as values, named arguments) | 1–2 days |
| 2 | `Budget`, `SizeUnit`, `BudgetMode` in lowering; validation and fixtures for every code | ½ day |
| 3 | Strict `binaryBudget`: file-size function in `std.fs`, the check in `src/project/ums_cli.psm` after the link and before `after` steps, the 90% warning | 1 day |
| 4 | `--size-report` (LLVM object API, demangling) | 2–4 days |
| 5 | `auto` Stage A (ladder) | 2–3 days |
| 6 | `auto` Stage B with static hotness: subset marking, per-function sizes, knapsack, corrections | 1–2 weeks |
| 7 | Hotness from the workload profile | 3–5 days |
| 8 | Plan reuse (§3.5), `--budget-report` | 2 days |
| 9 | Shipping measurement (§3.8) | 2–3 days |
| 10 | `memoryBudget` hosted cap (§5.2) with benchmark numbers | 3–5 days |
| 11 | Docs: a "Budgets" page in the docs app (both properties, units, strict vs auto, what is measured, the reports); the developers UMS page for where the check and search run; 0.4.0 release notes | 1–2 days |

Strict `binaryBudget` (steps 1–3) is about 3 days and is useful alone; `auto` is the bulk.
Freestanding `memoryBudget` (§5.3) follows the freestanding heap, whichever release that lands in.
