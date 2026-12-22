# Formal verification plan

Design and phased rollout for opt-in formal verification in Prismio: high-level functional
correctness contracts over pure Prismio values (Layer 1), translation validation of AIF's
lowered memory/layout plan (Layer 2), and unified resource budgets tied to `@noalloc` and
`pin` (Layer 3).

> **Status (2026-12-22):** the design below is from 2026-12-19. Part of Phase 0 is built (see
> *Phase 0 as built* under section 6); nothing is proved statically yet.
> Before this work, Prismio provided runtime memory verification (`prismio run --verify`), static
> allocation refusal (`@noalloc`), tier pins (`let pin(T1)`), and loop/relation range
> proving (`src/ir/ranges.psm`, `src/ir/relations.psm`). This plan extends those; it does
> not replace them.

---

## 1 · Decided design choices

| Axis | Decision |
|---|---|
| **Contract syntax** | Option B — contextual keyword clauses (`requires`, `ensures`, `invariant`, `decreases`) between signature and `{` |
| **Return binder** | Optional contract-only `-> name: Type` (defaults to `result` when unnamed; never in scope in `requires`; never creates a mutable body variable) |
| **Engine** | Hybrid — existing range/relation prover + SMT solver (Z3 / CVC5) for Layer 1; proof-hint escape hatches (`assert`, `invariant`, `decreases`, `lemma`); optional small proof checker later for Layer 2 |
| **Proof helper location** | Inline contracts on signatures; heavy ghost models and lemmas in optional sibling `*.spec.psm` files |
| **Default mode** | Gradual / opt-in — unannotated Prismio compiles untouched with runtime checks; functions with contracts are verified and get proven checks elided |
| **Spec language** | Pure subset of Prismio (`old(expr)`, `forall`, `exists`, pure `ghost fn` helpers) — no separate math DSL |
| **Debug builds** | Executable contract clauses are *also* checked at runtime in debug builds (for unproved/gradual callers) and *assumed* only when statically proved; non-executable clauses (`forall`, `decreases`, ghost-only specs) are compile-time only |
| **Scope** | Layer 1 (PIR functional + panic-freedom) → Layer 2 (AIF translation validation) → Layer 3 (unified resource/latency budgets) |

This supersedes the placeholder note in [TAG_PLAN.md](TAG_PLAN.md#L92) (`@requires` / `@ensures`
as debug-only tags): contracts are language clauses rather than `@tag`s because they carry
full parsed expressions and affect caller obligations (matching `TAG_PLAN.md`'s own rule
that contracts use keywords).

---

## 2 · Core architectural thesis: two-layer decoupled verification

Prismio should **not** imitate Rattle's separation-logic proofs over raw pointers and
lifetimes. Prismio's safe language hides lifetimes, refcounts, regions, and physical struct
layout — that is its strength:

```text
Prismio source + requires / ensures / invariant / decreases
        │
        ▼
  [ Layer 1: PIR Verifier ]          Proves contracts, bounds, overflow, and
  Pure values, linear place chains   termination for ALL inputs. No lifetimes,
  (no RC, no arenas, no SoA layout). no refcounts, no physical layout noise.
        │
        ▼
  [ AIF + Layout Optimizer ]         Untrusted! Infers T0–T4 tiers, ambient
  (src/aif/, src/aifcore/)           arenas, drops, RC, cycle collector, splits.
        │
        ▼
  [ Layer 2: Translation Validator ] Small checker proves the emitted memory
  Checks lowerings against source    and layout plan refines source PIR
  PIR semantics.                     (no UAF, no double-free, same values).
        │
        ▼
  Native binary (LLVM: x86_64, aarch64, wasm32)
```

Why this split matters:
- **Layer 1 stays short and readable.** Proofs over graphs, trees, ASTs, and `Vec<T>` don't
  fight `&'a mut`, `Pin`, `Rc<RefCell<...>>`, `Weak`, or `points-to` predicates.
- **Layer 2 doesn't have to verify AIF.** Like Rattle leaving its borrow checker and optimizer
  untrusted, Prismio validates each *emitted* memory/layout plan instead of proving the entire
  inference engine bug-free.
- **Resource budgets sit cleanly beside both.** `@noalloc`, `pin`, and future `@maxtier` /
  `@maxalloc` constrain *how* AIF lowers; `requires`/`ensures` constrain *what* the code computes.

---

## 3 · Syntax and scoping rules

### 3.1 Function contracts

```rust
fn max(x: Int, y: Int) -> Int
    ensures result >= x and result >= y
    ensures result == x or result == y
{
    if (x < y) { return y }
    return x
}

fn at(values: Vec<Int>, index: Int) -> Int
    requires index >= 0 and index < values.length
    ensures result == values[index]
{
    return values[index]
}
```

### 3.2 Optional contract-only named return (`-> name: Type`)

When `-> name: Type` is written, `name` replaces `result` inside `ensures`:

```rust
fn divide(a: Int, b: Int) -> q: Int
    requires b != 0
    ensures q * b + (a % b) == a
{
    return a / b
}
```

Rules:
- `-> ident : Type` vs `-> Type` is LL(1) unambiguous (a single lookahead for `:`).
- `q` is **only** in scope inside `ensures` clauses. Using `q` in `requires` is a compile error
  (the return value does not exist on entry).
- `q` is **not** declared as a variable inside the function body (no Go-style mutable return
  slot or naked `return`, which would conflict with move-only structs and `Vec<T>`).
- Naming the return value avoids collisions when a parameter or local is literally named
  `result`.

### 3.3 Generic functions and `where` ordering

Clauses appear in a fixed, readable order between the header and `{`:

1. `where` trait bounds
2. `requires` preconditions (may repeat)
3. `ensures` postconditions (may repeat)
4. `decreases` termination measure (optional; required under `@total`)

```rust
fn binarySearch<T>(items: Vec<T>, target: T) -> idx: Int?
    where T: Ord
    requires isSorted(items)
    ensures idx == none or items[idx!] == target
{
    ...
}
```

### 3.4 `inout` and `old(...)`

```rust
fn transfer(inout accounts: Vec<Account>, fromIdx: Int, toIdx: Int, amount: Int)
    requires fromIdx >= 0 and fromIdx < accounts.length
    requires toIdx >= 0 and toIdx < accounts.length
    requires amount > 0
    requires accounts[fromIdx].balance >= 0
    ensures sumBalances(accounts) == old(sumBalances(accounts))
    ensures accounts[fromIdx].balance >= 0
{
    if (fromIdx == toIdx) { return }
    let fromBal = accounts[fromIdx].balance
    let toBal = accounts[toIdx].balance
    if (fromBal < amount) { return }
    if (toBal > Int.MAX - amount) { return }
    accounts[fromIdx].balance = fromBal - amount
    accounts[toIdx].balance = toBal + amount
}
```

- `old(expr)` evaluates `expr` in the **entry** state of the function and is legal only inside
  `ensures` (and `assert` inside bodies).
- Inside `ensures`, `inout` parameters refer to their **exit** state.

### 3.5 Loops, invariants, and termination

```rust
fn sum(items: Vec<Int>) -> Int
    ensures result == specSum(items, items.length)
{
    let mut total = 0
    for i in 0..<items.length
        invariant i >= 0 and i <= items.length
        invariant total == specSum(items, i)
        decreases items.length - i
    {
        total = total + items[i]
    }
    return total
}
```

### 3.6 Quantifiers, pure helpers, and proof hints

- **Quantifiers** (compile-time only, never lowered to runtime loops):
  - `forall i in 0..<xs.length: xs[i] >= 0`
  - `exists i in 0..<xs.length: xs[i] == target`
- **Ghost helpers** (`ghost fn`): pure, total, allocation-free-to-runtime definitions usable
  only inside contracts and proof hints. They are erased completely before AIF and LLVM codegen.
- **Proof hints inside bodies**:
  - `prove expr` — asks the solver to establish an intermediate fact and keep it in scope for
    later goals (erased at runtime).
  - `lemma fn name(...) requires ... ensures ... { ... }` — reusable mathematical fact whose
    body is erased after verification.
- **Sibling spec files (`foo.spec.psm`)**: optional file beside `foo.psm` holding `ghost fn`
  models and `lemma` proofs so large specifications do not clutter implementation files.
- **Verification tags** (one lowercase word per [TAG_PLAN.md](TAG_PLAN.md)):
  - `@total` — proves the function terminates and never panics/traps.
  - `@trust` — assumes a function's contract without proving its body (for `extern fn` or
    staged migration); printed in verification summaries and CI manifests so assumptions are
    auditable.
  - `@unverified` — opts a function out inside a module compiled with `--prove`.

---

## 4 · Purity and contract soundness rules

A function or expression may appear in `requires` / `ensures` / `invariant` / `decreases` only if
it is **pure**:
- No I/O, no global mutable state, no `spawn` / channels, no `extern fn` unless explicitly
  marked pure (`@trust`).
- No observable mutation of arguments (a callee must not take `inout` or `sink`).
- Integer semantics in specs use **mathematical integers** (`Int` in overflow obligations is
  range-checked against the concrete width `Int`, `Int<N>`, `UInt<N>`).
- Calls to a function with `requires` inside another contract must themselves satisfy the
  callee's `requires` (well-formedness obligation).
- **No silent unsoundness:** if a contract contains an unproved assumption (`@trust`,
  `extern fn`, or solver timeout), the compiler emits a diagnostic and does **not** elide
  runtime bounds/overflow checks for that path.

---

## 5 · Compiler integration points

| Stage | Existing files | New / changed work |
|---|---|---|
| **AST** | `src/ast/nodes.psm`, `src/ast/fn_attrs.psm` | Add contract clause nodes (`REQUIRES`, `ENSURES`, `INVARIANT`, `DECREASES`, `PROVE`, `GHOST_FN`) and optional return-binder name on function nodes |
| **Parser** | `src/parse/decl.psm`, `src/parse/stmt.psm`, `src/parse/expr.psm` | Parse contextual keywords after header / loop header; parse `-> ident: Type`; parse `old(...)`, `forall`, `exists`, `prove` |
| **Sema** | `src/sema/checker.psm`, `src/sema/ranges.psm`, `src/sema/tags.psm` | Type-check contract expressions; enforce return-binder scoping (`q` forbidden in `requires`); enforce purity; validate `@total`, `@trust`, `@unverified`; load optional `*.spec.psm` |
| **PIR** | `src/pir/graph.psm`, `src/pir/builder.psm`, `src/pir/verify.psm`, `src/pir/verify_state.psm` | Lower contracts onto PIR function headers (reusing PIR's linear state chains per place for `old(...)` and `inout`); generate verification conditions (VCs) |
| **Solver / VC driver** | *(new)* `src/verify/` (or `tools/verify/` out-of-process worker) | Translate PIR VCs to SMT-LIB2; run Z3/CVC5 incrementally with per-function cache and deterministic timeouts; format concrete **counterexamples** back onto source spans |
| **IR / range prover** | `src/ir/ranges.psm`, `src/ir/relations.psm` | Import **proved** preconditions and loop invariants as anchor facts so proven bounds and overflow checks are deleted from LLVM IR |
| **Debug runtime checks** | `src/ir/` | In debug builds, emit checks for executable `requires` / `ensures` / `invariant` clauses so unproved callers still fail loudly |
| **AIF / Layout (Layer 2)** | `src/aif/`, `src/aifcore/tiers.psm`, `src/aifcore/arenas.psm`, `src/aifcore/layout_search.psm` | Emit a checkable memory/layout certificate per function and validate tier, drop, arena-reset, RC, and hot/cold split preservation |
| **Resource budgets (Layer 3)** | `src/aif/noalloc.psm`, `src/aifcore/tiers.psm` | Unify `@noalloc` and `pin` with `@maxtier(...)`, `@noatomics`, `@nocycles`, `@maxalloc(...)`, `@maxframe(...)` |

### Self-hosting & seed rule

Per [CLAUDE.md](../CLAUDE.md), `src/` must stay buildable by the pinned seed in
`bootstrap/zstage.json`:
1. Land AST, parser, sema, and PIR support without using contracts inside `src/` itself.
2. Cut, verify, and publish a seed only *before* any compiler code in `src/` itself starts
   using `requires` / `ensures` / `-> name: Type`.
3. Keep behavior-preserving changes byte-identical for all unannotated programs in `tests/`
   and `benchmarks/hosted/prismio/`.

---

## 6 · Phased rollout

### Phase 0 — Contract syntax, purity, and debug checks
- Parse Option B clauses, optional `-> name: Type`, loop `invariant` / `decreases`, `old(...)`,
  `ghost fn`, `prove`, and `*.spec.psm`.
- Type-check contracts and enforce purity + scoping in `src/sema/`.
- Emit runtime checks in debug builds for executable clauses (fulfills the `TAG_PLAN.md` item).
- **Exit gate:** new `tests/test_*.psm` and `tests/neg_*.psm` fixtures cover parsing, scoping
  errors (`q` in `requires`), purity errors, and debug runtime traps; `prismio verify` passes.

#### Phase 0 as built (2026-12-22)

Done: `requires`, `ensures`, `-> name: Type`, `old(expr)`, loop `invariant` and `decreases` on
`for`, `while` and `loop`; the type, scope and purity rules; runtime checks; formatter indentation.
The work is in `src/parse/contracts.psm` and `src/sema/contracts.psm`, which rewrites checks into
`assert` calls, so no pass after sema changed.

Choices made where this document left them open or assumed otherwise:

- **Which builds check.** `--debug` is the zero-analysis level and may not change what a program
  does, so it does not turn checks on. `--contract-checks`, a profile with overflow checks, and
  `prismio test` do.
- **`invariant`** runs at the start of each iteration, not after the last one.
- **`old(expr)`** must be a plain value (`Int`, `Bool`, `Char`, a float, a payload-free enum).
- **Purity** is refused by rule: a clause's own call with `inout` or `sink`; then, followed
  through callees, foreign `extern fn`, a standard module with outside effects, `spawn`/`join`,
  and assigning or changing a global. It does not see a write through raw memory, atomics, or a
  local alias of a global.
- **A closure written in a clause** is still generated, unused, in a build without checks.
- **Code intelligence** (find references, rename) has not been checked against names used only
  inside a clause.
- **A local may not hide** a name an `ensures` clause reads.
- **Compile-time evaluation** (`const fn` in a constant) does not check contracts.
- **A clause on a function with no body** (`extern fn`, a trait's declaration) is a parse error.

`forall` / `exists`, `ghost fn`, `lemma fn` and `prove` are parsed, typed and erased. A call is a ghost or
lemma call only if it resolves to one; where it cannot be told from an ordinary function of the
same name it is refused. A clause
using a quantifier or ghost function is never run, so it is unchecked until Phase 1. `old(e)` in
such a clause has no plain-value restriction. `old` is not accepted inside `prove`. Ghost
functions in a precompiled library's contracts are untested.

Trait method clauses are copied into each implementation before type checking, so they are typed
and checked as the implementation's own, once per implementation; with none they are not checked
at all. Traits from a precompiled library are untested.

`@trust` is accepted on `extern fn` only, where it has an effect today: a clause may call it.
`@total` requires `decreases` on `while`, `loop` and direct recursion, and proves nothing.

Left in Phase 0: `*.spec.psm`. It needs a rule for private names across the two files and a place
in the module loader, build cache keys and packaging; ghost and lemma functions work today in the
module itself or in an imported one. `@unverified` waits for `--prove`: with nothing to opt out of, it would mislead.

One correction to the examples for Phase 1: `divide` with only `requires b != 0` is not
panic-free, since `Int.MIN / -1` overflows.

### Phase 1 — Layer 1 VC generation + SMT-LIB2 backend (`prismio check --prove`)
- Generate verification conditions from PIR (which already tracks place versions linearly in
  `src/pir/verify_state.psm`).
- Start with pure arithmetic, `Vec<T>` / `Array<T, N>` / `[T]` bounds, `Option`/`Result`,
  structs, `inout` (including aliasing like `fromIdx == toIdx`), and single loops with
  `invariant` / `decreases`.
- Feed solver queries through a versioned, content-hashed cache so unchanged functions re-verify
  instantly.
- Translate SMT models back into human-readable counterexamples anchored to source lines
  (e.g. `accounts = [Account { balance: 100 }], fromIdx = 0, toIdx = 0, amount = 50`).
- **Exit gate:** verified `transfer`, `binarySearch`, `at`, `divide`, and `sum` prove with
  concrete counterexamples produced when any bug is reintroduced.

### Phase 2 — Optimizer integration (elide proven checks)
- Feed proved `requires` and `invariant` facts into `src/ir/ranges.psm` and
  `src/ir/relations.psm`.
- Delete bounds and overflow checks **only** for sites carrying a passing verification verdict
  (never on timeout, `@trust`, or unverified callers).
- Record verified/elided counts and `@trust` assumptions in `prismio aif --manifest`.
- **Exit gate:** benchmarks confirm zero-check codegen on verified loops with identical
  observable behavior against unverified builds.

### Phase 3 — Scale to cyclic/shared graphs & `@total`
- Add heap-abstraction / functional-model encoding for recursive structs and shared graphs
  (including cycles) at the PIR level, staying free of RC/arena/layout details.
- Enforce termination (`decreases` lexicographic measures) and panic-freedom under `@total`.
- Add `forall`/`exists` trigger controls for complex properties (plus clear
  diagnostics when solver instantiations blow up or time out).

### Phase 4 — Layer 2: AIF translation validation
- Define a compact certificate emitted alongside each lowered function covering:
  - T0/T1/T2/T3/T4 tier assignment validity (no premature free, no dangling view),
  - arena extent & call-site bracketing lifetimes,
  - element dispositions & generated `__aif_release_T` completeness,
  - hot/cold field-split (and future SoA / bit-pack) equivalence to source PIR fields.
- Validate certificates independently of `src/aifcore/` (a bug in AIF inference fails
  validation instead of silently emitting UB).
- **Prerequisite:** close remaining `rc:none` leak classes in [KNOWN_ISSUES.md](KNOWN_ISSUES.md)
  so "zero leak" can be part of the validation target where claimed.

### Phase 5 — Layer 3: Unified resource & latency budgets
- Generalize [noalloc.psm](../src/aif/noalloc.psm) and `pin` into call-graph-checked tags:
  - `@maxtier(T1)` / `@maxtier(T2)`
  - `@noatomics` (forbids T4a)
  - `@nocycles` (forbids T4b)
  - `@maxframe(bytes)` / `@maxalloc(bytes)` (where loops/sizes are statically bounded)
- Combine with Layer 1 `@total` so hot-path functions can state *both* "logic is correct" and
  "never touches the heap, atomics, or cycle collector."

---

## 7 · Honest boundaries and trust base

Even after Phases 0–5 land, document clearly what **is** and **is not** guaranteed:

- **Trusted:** SMT solver (unless proof-checking SMT certificates like Alethe/Carcara is added
  in a later phase), LLVM backend (until/unless backend translation validation is added),
  runtime allocator/RC/cycle collector (`runtime/*.c`), hardware/OS, and every `@trust` /
  `extern fn` contract.
- **Not solved automatically:** wrong specs (proving the wrong business rule still passes),
  hard wall-clock timing / cache side channels, and arbitrary FFI code written in C.
- **Non-goal:** requiring proofs for ordinary Prismio code. Zero-annotation Prismio remains the
  default.

---

## 8 · Open decisions to resolve before Phase 1

1. **Solver packaging:** shell out to system `z3`/`cvc5` vs vendor/bundle a pinned solver binary
   (note Prismio already pins LLVM via `tools/setup.py` for reproducibility).
2. **Proof certificate checking:** trust Z3/CVC5 directly in Phase 1, or require checkable
   certificates (e.g. Alethe/LFSC) in CI / `--verify-strict`?
3. **`Int` arithmetic default in contracts:** treat `+` in specs as unbounded math `ℤ` with
   separate overflow obligations on code expressions (recommended, matches Rattle/Dafny), or
   64-bit wrapping bitvectors?
4. **Formatter rules:** exact indentation and blank-line conventions for multi-line `requires` /
   `ensures` / `invariant` clauses in `src/fmt/`.
5. **Solver timeout determinism:** enforce deterministic resource limits (`rlimit`, not wall-clock
   seconds) so CI and local builds never disagree on whether a proof passes.
