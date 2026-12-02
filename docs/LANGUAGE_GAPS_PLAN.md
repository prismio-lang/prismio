# Language gaps, and the plan to close them

Started 2026-11-11; trimmed to the open rows 2026-11-29. What is built is in [Built](#built), one line each.
The commit message is the record of how it was built. Priority: **P0** blocks ordinary programs, **P1** is something
nearly every language has and users hit within a day, **P2** can wait.

A row's **Evidence** is the compiler's answer to a probe (`prismio check` on a small `.psm`) or the docs page that
says so. A failed probe shows only that the spelling tried was refused. Re-run the probe before building a row.

## Open

### Absence handling (F)

F1 to F7 are [built](#built).

### Aggregates

| # | Gap | Evidence | Pri |
|---|---|---|---|
| A7 | Tuple structs `struct P(Int, Int)`, unit structs `struct Marker` | `P3201 expected { in struct body` | P2 |
| A10 | Anonymous unions `Int \| String` | per docs | P2 |
| A11 | Associated `const` in an `impl` | `P3201 an impl block holds fn, prop and let …` | P2 |
| A12 | Nested structs inside a generic struct; a bare nested name in an `impl` or a signature | `neg_385`; A1's limits | P2 |
| A13 | Struct and tuple patterns in `match` arms and in parameters (only `let` has them) | A3's limits | P2 |

### Control flow and patterns

| # | Gap | Evidence | Pri |
|---|---|---|---|
| B10 | `break` with a value (the other half of B1) | B1's limits | P1 |
| B12 | `?` converting the error (`From`); `?` in a closure's expression body or in a global | B2's limits | P1 |
| B13 | Pattern leftovers: `\|` combined with tested arms; open ranges `lo..` and `..hi`; `n @ pat`; `if let … and cond` | B4–B6, B3 limits | P2 |
| B7 | Optional chaining `p?.x` | `optionals.md` "Not in 0.3" | P2 |
| B8 | `defer` | `unknown identifier defer`; `SIMPLIFICATION_AUDIT.md` row 11 wants it | P2 |
| B9 | A `Never` type. `@noreturn` covers declared functions (`src/sema/flow.psm`); builtins are still matched by name (`semaCallNeverReturns`) | `SIMPLIFICATION_AUDIT.md` row 21 | P2 |

### Functions, closures, traits

| # | Gap | Evidence | Pri |
|---|---|---|---|
| C2 | Spawning a function value (rule 4 of `CLOSURES_PLAN.md`) | `closures.md` | P2 |
| C3 | Expression-bodied functions; non-constant defaults; named arguments on `extern fn`, closures and type-qualified calls | `functions.md` "Not implemented" | P2 |
| C5 | `impl Trait` in return position (not probed) | none | P2 |
| C6 | A generic method in a `trait`, and with it a pack bounded by a type parameter | `P3201 a generic method in a trait is not supported yet`; KNOWN_ISSUES *Traits* | P2 |
| C7 | `import m as n`; re-exports | `modules.md` | P2 |
| C8 | A closure with its own pack (needs generic closures) | `variadics.md` | P2 |

### Standard library

| # | Gap | Evidence | Pri |
|---|---|---|---|
| D1 | More adapters and terminals past `map`/`filter`/`sum`/`count`/`collect`/`any`/`all` (`take`, `zip`, `enumerate`, `fold`, `for x in it` over an adapter); a generic method in a trait would let them be methods | `std/collections/iter.psm` | P2 |
| D2 | `VecDeque`, a priority queue (a min-heap, O(n) heapify, `peek`/`pop` returning `T?`), a sorted map; `pop`/`removeAt` without `T: Copy` | the `priority_queue` benchmark is `unsupported` | P1 |
| D4 | Dates, time zones, timers | roadmap | P2 |
| D5 | `select` over channels; non-blocking send and receive; mutexes, atomics, condvars; cancellation | `concurrency.md` | P2 |
| D6 | Doc comments that a tool extracts | `lexical-structure.md` | P2 |
| D7 | The `json_parse` and `json_serialize` benchmarks over `std.json` | `benchmarks.json`: `unsupported` | P2 |

### Tooling

| # | Gap | Evidence | Pri |
|---|---|---|---|
| E6 | Editor leftovers (**2026-12-02: named-argument labels, narrowed reads and `@tag`/`name:` colours done; the snippets, JetBrains `@tag` name colour and an inline struct's outline entry remain**). Go-to-definition on an inline struct lands on its field. `t.0.1` is coloured as a float. The snippets use the old spellings. There is no outline entry for an inline struct. Hover and rename on `$` temporaries are untested. Editor support for B3–B6 and A4 is unchecked past the index | the 2026-11-11 editor pass | P1 |
| E2 | A linter for programs (`prismio gate`'s lint is the compiler's own) | roadmap | P2 |
| E3 | A package registry and version solving | roadmap, KNOWN_ISSUES | P2 |
| E4 | WebAssembly past IR (blocked on a libc) | roadmap | P2 |
| E5 | An `unsafe` block; borrow-checking for `&` pointers. `&x`, `sizeOf` and `offsetOf` exist (`std/sys/raw.psm`) | `low-level.md`; KNOWN_ISSUES *Language surface* | P2 |

### Docs that are wrong

- `language/index.md`: "there is no dynamic dispatch or trait object". `dyn Trait` works, and `traits.md` documents it.

## Rules for every row

- **New syntax waits for the seed before `src/` uses it.** Teach the frontend, run `prismio seed`, have the
  maintainer commit the seed, then use the syntax in `src/`.
- **Additive changes must not move existing IR.** `prismio suite` should be all `cached K2` on `tests/` and
  `benchmarks/hosted/prismio/`, and `prismio verify` should be green before merging.
- **Lower to forms the back end already handles.** Rewrite in the parser when the rewrite needs no types (every row
  built so far did); otherwise rewrite in place in sema. Avoid new IR node kinds.
- **Each row's change includes:** a `test_` and a `neg_` fixture; for anything owned, a `--verify` run with 0 leaked;
  both doc apps with compiler-checked examples; the language server, `prismio fmt` and both editor grammars.

## Release split (proposed 2026-12-02, audited against `RELEASE.md`, the other plans and the tree)

**Rule.** 0.3.0 is what is built, plus whatever (a) finishes a feature 0.3.0 already announces, so its notes carry no
"not yet" hole a user hits on day one, (b) is cheap and additive, or (c) would be a breaking change if left to 0.4.0.
Everything else waits. New syntax cannot be used in `src/` until a seed is cut from the tagged compiler (`RELEASE.md`
step 5), so **dogfooding the 0.3.0 features in `src/` is 0.4.0 work by construction**.

### Finish for 0.3.0

| Row | Why it is in | Size |
|---|---|---|
| C1 operator overloading (`Add`, `Sub`, `Mul`, `Div`, `Neg`) | P1; `Copy`/`Eq` already go through traits, so arithmetic on a user type is the first thing a day-one user tries. Additive | M |
| C4 `@derive(Eq, Display, Copy…)` | P1; the tag machinery is built; also the prerequisite JSON asked for | M |
| A5 struct update `P { x: 5, ..p }`, A6 field defaults | P1; A6 reuses the parameter-default machinery C3 just built, so the pair is a day | S |
| B11 statements before the value in an `if`/`match` branch | B1's headline limit: the feature is announced in the notes, and "one expression only" is the first complaint | M |
| D3 `wrapping`/`checked`/`saturating`, random numbers | P1; std only, no compiler change | S |
| C2: `if`/`match` with closure branches | Today the temporary silently takes the first branch's closure type. Either build it or **refuse it with a clear error** (the minimum for 0.3.0); the optional function type is additive and can wait | S (error) |
| E6 editor leftovers for B3-B6, A4, C3, F4, F5, C2 inference (index, hover, completion, snippets, both extensions) | P1; every language feature of this release has to work in the editor, and the VS Code and JetBrains plugins ship against it | M |
| The leaks in KNOWN_ISSUES that this cycle's features hit (`iter` adapters; a helper that wraps its argument) | **Decided 2026-12-02: listed as a known limit** (0.3.0 notes; not unsound, 0 violations). A fix is a new AIF ownership rule that must be reconciled with the existing owners, too risky at release. Revisit in 0.4.0 | L, or notes |

### Move to 0.4.0

| Row | Why it waits |
|---|---|
| B10 `break` with a value, B12 `?` with `From`, B13 pattern leftovers, B7 `p?.x`, B8 `defer`, B9 `Never` | All additive and P2, or P1 with a workable spelling today (`let x = loop { … }` is rare) |
| C2: optional function type, spawning a function value | Additive; spawning needs its own design (rule 4 of `CLOSURES_PLAN.md`) |
| C3 leftovers: expression-bodied functions, non-constant defaults, named arguments on `extern fn`, closures, type-qualified calls | Additive. Non-constant defaults also need `BUDGET_PLAN.md`'s calls-as-values |
| A7, A10-A13, C5-C8 | P2, additive |
| D1 more adapters (`take`, `zip`, `enumerate`, `fold`); D2 `VecDeque`, priority queue, sorted map; D4-D7 | P2, or P1 with a big design (D2 wants `pop` without `T: Copy`) |
| E2-E5 | roadmap |
| `std.json` rebuild, `Simd<T, N>`, a non-allocating document view | See below: this is a contradiction in the plans |
| UMS part 1 (profiles, `optimization`, built-in enums, the `build.ums` formatter) | See below |
| Dogfooding: using named arguments, narrowing, `match` on optionals and inferred closures in `src/` | Needs the 0.3.0 seed first |
| `BUDGET_PLAN.md` (already v0.4.0), `REGISTRY_PLAN.md` (v0.5.0), `STAGE0_PLAN.md` (seed out of git; not built) | Already scheduled |
| PIR from `PIR_PLAN.md` §20.5 | Scheduled for 0.4 in the plan |

### Two plans disagree with this one (decided 2026-12-02)

**Decision:** the `std.json` rebuild, SIMD and the view move to 0.4.0 (`JSON_PLAN.md` updated). UMS part 1 **stays in 0.3.0**.

1. **`JSON_PLAN.md` says `std.json`'s rebuild is v0.3.0 "after" three language features**: portable SIMD
   (`Simd<T, N>`, `Mask`, `swizzle`, `clmul`; five builtin tables each), `@derive` for a `std` trait, and a view that
   iterates without allocating. None of the three exists (`grep Simd src std` is empty), and it says that
   if a prerequisite slips, `std.json` moves with it and today's `std/json.psm` stays. **Recommendation: move
   the rebuild, SIMD and the view to 0.4.0; keep `@derive` (C4) in 0.3.0.** SIMD is a language feature of its own, with a
   backend lowering per target, and it is the largest item in any plan.
2. **`UMS_PLAN.md` part 1 is "v0.3.0 (next)"** and has not started (`ums/model/lowering.psm` has no `inherits` and
   `profiles` still accepts only `debug` and `release`). It moves debug builds to -O1, touches `build.ums` and
   needs a promoted host. **Recommendation: 0.4.0 with part 2**, which `BUDGET_PLAN.md` already puts there, unless it
   is already under way (`build.ums` carries a one-line uncommitted change from you).

### Release work that is not a feature (from `RELEASE.md`, status as of today)

- The release notes page `releases/0.3.0.md` lists none of: named and default arguments, `match` on optionals,
  narrowing, inferred closure parameters, `std.collections.iter`, the capture-assignment error. Each is in the
  CHANGELOG; the page needs them, a migration note for the closure-capture error (the only one that can reject a
  program that compiled), and its `lastUpdated` date.
- `docs/KNOWN_ISSUES.md` is current to 2026-11-29 for the leak table; re-run it, and the "Not re-run" entries, on the
  candidate.
- Gate order: `prismio build` twice, `prismio gate`, push (needs your go-ahead), `ci.yml` on the pushed commit for the three
  platforms, `prismio release` on each, the clean-environment smoke test, then tag, publish, **then** cut the seed.
- Both doc apps: `verify-doc-examples.mjs` against the packaged toolchain. This session's new examples have only been
  run with the debug compiler.
- The editor extensions (`vscode-plugin`, `jetbrains-plugin`) hold local, unpushed commits and need their own release.
- A `v1.0.0` tag already exists and predates this work (`RELEASE.md`); it is not touched.

## Built

Each line is what was built and what it left out. The commit message has the rest.

| Row | What | Commit |
|---|---|---|
| F1, F2, F6 | `==`/`!=` between two optionals is an error; `a.matches(b)` in `std/core/eq.psm`. `(a ?? 0) == (b ?? 0)` stays legal (the fallback is the program's choice) and is documented; generic `Eq` on a scalar `T?` still counts two `none`s as equal | 2026-11-29 |
| E1 | `typeName(x)` and `check --type-of`. A position inside a generic template has no type | 2026-11-29 |
| A8 | `+=` and friends on a field, element, map entry or tuple element, the target evaluated once. Overwriting a `String` field still leaks as `=` does (KNOWN_ISSUES, displaced field values) | 2026-11-29 |
| A9 | `type Name = T`, generic and `private`. `internal` is not checked at a package edge, and messages name the expanded type | 2026-11-29 |
| A5, A6, B11, C1, C2, C4, D3 | Struct update and field defaults; statements before a branch value (`if`/`match` that ends a branch is its value); `+ - * /`, `-` through `Add`..`Neg`; closure branches and `(fn(..) -> ..)?`; `@derive(Eq, Display, Copy, Ord)` on non-generic structs; wrapping/checked/saturating on `Int` and `I64`, `std.random`. Not yet: operator `Output` types, `@derive` on enums/generics, `Default`/`Key` derives, checked arithmetic on the other widths | 2026-12-02 |
| F4, F5, F7 | `match` on `T?` (`none` and a name); narrowing in `if`, `and`, `else` of `== none`, and after an early exit, written `expect(x)` in place; `?` advice between `T?` and `Result`. Not through a loop condition, a field or a global | 2026-12-02 |
| C3 | `name: value` arguments and `p: T = const` defaults on functions, methods and generics (`sema/named_args.psm`); the first declaration that can take the call. Refused on extern, closures, builtins, packs | 2026-12-02 |
| D1, C2 (inference) | Inferred closure parameter types (`fn(...)` types and `F: Fn(T) -> U` bounds, assoc types and `Iterator<Item = A>` constraints through generic impls); `std.collections.iter` | 2026-12-02 |
| C2 (first part) | `fn(A) -> R` values by defunctionalization: closures and named functions stored, returned, composed and called; borrowed captures refused | 2026-11-29 |
| A1 | Nested structs: inline `f: struct { … }` and scoped `struct Name { … }`, reached as `Owner.Name`; hoisted by the parser to `Owner$$name`; a brace literal works wherever a struct is expected. Not inside a generic parent (A12) | `238aed9` |
| A3 | Destructuring `let P { x, y: b, .. } = p`. `let` only (A13) | `6b369bc` |
| A2 | Tuples `(A, B)`, `(a, b)`, `t.0`, `let (a, b) = t`, as `Tuple2`–`Tuple4` in `std/core/tuple.psm`. No `Ord`/`Key`/`Display`, no one-element tuple or `()` | `100cdfe` |
| B1 | `if` and `match` as values. A branch is one expression (B11); no `break` value (B10) | `2398c4a` |
| B2 | `?` for `Result` and `T?`; `match` without parentheses or braces. No `From` (B12) | `2aaeaae` |
| — | Editor support for A1–A3, B1 and B2 (index, formatter, tuple display) | `54443eb` |
| B3, F3 | `if let`, `while let`, `let … else` | `d68f7d6` |
| B4–B6 | Match guards, range arms (`1..5` includes 5) and string arms; the last arm must be an unguarded `_` | `c0d8449` |
| A4 | Patterns nested inside a variant pattern | `4d5d955` |
| — | Tags `@name` / `@name(args)`; `@deprecated`, `@inline`, `@hot`/`@cold`, `@noreturn`, `@symbol` and the rest | `bea6d4d`, `9eb8ddf` |
| — | `@test`, `@expect` and `prismio test` (`src/sema/testing.psm`, `src/project/test_run.psm`, `testing.md`) | `40f923a` |
