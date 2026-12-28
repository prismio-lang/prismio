# Language gaps

What the language still lacks, for the release after 0.3.0 (0.4.0). What shipped in 0.3.0 is in the
[CHANGELOG](../CHANGELOG.md), and how each piece was built is in `git log`. Priority: **P0** blocks ordinary programs,
**P1** is something nearly every language has and users hit within a day, **P2** can wait.

A row's **Evidence** is the compiler's answer to a probe (`prismio check` on a small `.psm`) or the docs page that says so.
A failed probe shows only that the spelling tried was refused: re-run it before building a row.

## Open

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
| D1 | More adapters and terminals past `map`/`filter`/`sum`/`count`/`collect`/`any`/`all` (`take`, `zip`, `enumerate`, `fold`, `for x in it` over an adapter); a generic method in a trait would let them be methods | `std/iter.psm` | P2 |
| D2 | `VecDeque`, a priority queue (a min-heap, O(n) heapify, `peek`/`pop` returning `T?`), a sorted map; `pop`/`removeAt` without `T: Copy` | the `priority_queue` benchmark is `unsupported` | P1 |
| D4 | Dates, time zones, timers | roadmap | P2 |
| D5 | `select` over channels; non-blocking send and receive; mutexes, atomics, condvars; cancellation | `concurrency.md` | P2 |
| D6 | Doc comments that a tool extracts | `lexical-structure.md` | P2 |
| D7 | The `json_parse` and `json_serialize` benchmarks over `std.json` | `benchmarks.json`: `unsupported` | P2 |

### Tooling

| # | Gap | Evidence | Pri |
|---|---|---|---|
| E2 | A linter for programs (`prismio gate`'s lint is the compiler's own) | [LINT_PLAN.md](LINT_PLAN.md) | P2 |
| E3 | Local project paths and direct package `.plib` dependencies in v0.4.0. Registry and exact-version resolution in v0.5.0 | [UMS_PLAN.md §5.1–5.2](UMS_PLAN.md#51-local-libraries-and-dependencies), [REGISTRY_PLAN.md](REGISTRY_PLAN.md) | P2 |
| E4 | WebAssembly: freestanding modules built (2026-12-22); `wasm32-wasip3` with hosted `std` built (2026-12-23), not yet shipped | roadmap | P2 |
| E5 | An `unsafe` block; borrow-checking for `&` pointers. `&x`, `sizeOf` and `offsetOf` exist (`std/sys/raw.psm`) | `low-level.md`; KNOWN_ISSUES *Language surface* | P2 |

### Docs that are wrong

- `language/index.md`: "there is no dynamic dispatch or trait object". `dyn Trait` works, and `traits.md` documents it.

## Also for 0.4.0

- **`std.json` rebuild, `Simd<T, N>` and a non-allocating document view** (`JSON_PLAN.md`); today's `std/json.psm` ships unchanged
  in 0.3.0.
- **Dogfooding.** `src/` can now use what 0.3.0 added (named arguments, narrowing, `match` on optionals, inferred closure
  parameters), because the seed parses it.
- **Local package builds.** `library(...)` emits a package `.plib`. Local source projects and prebuilt
  files use the same project `lib/` and `lib/shared/` layout. See [UMS_PLAN.md §5.1–5.2](UMS_PLAN.md#51-local-libraries-and-dependencies).
- `BUDGET_PLAN.md` is scheduled in its own file. What PIR has not built is [`spec/PIR.md`](spec/PIR.md) §19.
- **A helper that wraps its argument in a struct it returns leaks one block** (not unsound; `KNOWN_ISSUES.md`). Needs a new
  ownership rule in AIF reconciled with the existing owners.
- Not yet in 0.3.0's features: operator `Output` types, `@derive` on enums and generics and the `Default`/`Key` derives, checked
  arithmetic on the integer widths other than `Int` and `I64`, narrowing through a loop condition, a field or a global.

## Rules for every row

- **New syntax waits for the seed before `src/` uses it.** Teach the frontend, run `prismio seed`, have the
  maintainer commit the seed, then use the syntax in `src/`.
- **Additive changes must not move existing IR.** `prismio suite` should be all `cached K2` on `tests/` and
  `benchmarks/hosted/prismio/`, and `prismio verify` should be green before merging.
- **Lower to forms the back end already handles.** Rewrite in the parser when the rewrite needs no types (every row
  built so far did); otherwise rewrite in place in sema. Avoid new IR node kinds.
- **Each row's change includes:** a `test_` and a `neg_` fixture; for anything owned, a `--verify` run with 0 leaked;
  both doc apps with compiler-checked examples; the language server, `prismio fmt` and both editor grammars.
