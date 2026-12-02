# Language gaps, and the plan to close them

Started 2026-11-11; trimmed to the open rows 2026-11-29. What is built is in [Built](#built), one line each.
The commit message is the record of how it was built. Priority: **P0** blocks ordinary programs, **P1** is something
nearly every language has and users hit within a day, **P2** can wait.

A row's **Evidence** is the compiler's answer to a probe (`prismio check` on a small `.psm`) or the docs page that
says so. A failed probe shows only that the spelling tried was refused. Re-run the probe before building a row.

## Open

### Absence handling (F): first, because it is cheap and it is a safety hole

F1, F2 and F6 are [built](#built): `==` between two optionals is refused and `a.matches(b)` replaces it.

| # | Gap | Evidence | Pri |
|---|---|---|---|
| F5 | `match` on a `T?` | `optionals.md` "Not in 0.3" | P1 |
| F4 | Flow narrowing after `x != none` | `optionals.md` "Not in 0.3" | P2 |
| F7 | Nothing steers a failure that must say *why* to `Result` rather than `T?` | `optionals.md` | P2 |

### Aggregates

| # | Gap | Evidence | Pri |
|---|---|---|---|
| A5 | Struct update `P { x: 5, ..p }` | `P3201 … found ..` | P1 |
| A6 | Field defaults `x: Int = 3` | `P3201 … found =` | P1 |
| A7 | Tuple structs `struct P(Int, Int)`, unit structs `struct Marker` | `P3201 expected { in struct body` | P2 |
| A10 | Anonymous unions `Int \| String` | per docs | P2 |
| A11 | Associated `const` in an `impl` | `P3201 an impl block holds fn, prop and let …` | P2 |
| A12 | Nested structs inside a generic struct; a bare nested name in an `impl` or a signature | `neg_385`; A1's limits | P2 |
| A13 | Struct and tuple patterns in `match` arms and in parameters (only `let` has them) | A3's limits | P2 |

### Control flow and patterns

| # | Gap | Evidence | Pri |
|---|---|---|---|
| B10 | `break` with a value (the other half of B1) | B1's limits | P1 |
| B11 | `if`/`match` value branches with statements before the value | B1's limits | P1 |
| B12 | `?` converting the error (`From`); `?` in a closure's expression body or in a global | B2's limits | P1 |
| B13 | Pattern leftovers: `\|` combined with tested arms; open ranges `lo..` and `..hi`; `n @ pat`; `if let … and cond` | B4–B6, B3 limits | P2 |
| B7 | Optional chaining `p?.x` | `optionals.md` "Not in 0.3" | P2 |
| B8 | `defer` | `unknown identifier defer`; `SIMPLIFICATION_AUDIT.md` row 11 wants it | P2 |
| B9 | A `Never` type. `@noreturn` covers declared functions (`src/sema/flow.psm`); builtins are still matched by name (`semaCallNeverReturns`) | `SIMPLIFICATION_AUDIT.md` row 21 | P2 |

### Functions, closures, traits

| # | Gap | Evidence | Pri |
|---|---|---|---|
| C2 | The rest of [function types](CLOSURES_PLAN.md): optional function types, `if`/`match` with closure branches, spawn. Inferred parameter types and the capture-assignment diagnostic are built | `closures.md` "Not in 0.3" | P1 |
| C1 | Operator overloading for `+ - * /` and unary `-` (`Add`, `Sub`, `Neg`). `==` already goes through `Eq`, and indexing through `at` | `operator + requires numeric operands` | P1 |
| C4 | `@derive(Eq, Display, …)`. Tags exist (`src/sema/tags.psm`), but every tag so far is a marker or a hint. A derive generates an `impl`, so it needs its own lowering | `SIMPLIFICATION_AUDIT.md` row 18 | P1 |
| C3 | Named and default arguments ([design](#named-and-default-arguments-c3)); expression-bodied functions | `functions.md` "Not implemented"; P0 in `XEFY_PLAN.md` X3 | P1 |
| C5 | `impl Trait` in return position (not probed) | none | P2 |
| C6 | A generic method in a `trait`, and with it a pack bounded by a type parameter | `P3201 a generic method in a trait is not supported yet`; KNOWN_ISSUES *Traits* | P2 |
| C7 | `import m as n`; re-exports | `modules.md` | P2 |
| C8 | A closure with its own pack (needs generic closures) | `variadics.md` | P2 |

### Standard library

| # | Gap | Evidence | Pri |
|---|---|---|---|
| D1 | More adapters and terminals past `map`/`filter`/`sum`/`count`/`collect`/`any`/`all` (`take`, `zip`, `enumerate`, `fold`, `for x in it` over an adapter); a generic method in a trait would let them be methods | `std/collections/iter.psm` | P2 |
| D2 | `VecDeque`, a priority queue (a min-heap, O(n) heapify, `peek`/`pop` returning `T?`), a sorted map; `pop`/`removeAt` without `T: Copy` | the `priority_queue` benchmark is `unsupported` | P1 |
| D3 | `wrapping`/`checked`/`saturating` arithmetic; random numbers | nothing in `std/math.psm` or `std/core/number.psm` | P1 |
| D4 | Dates, time zones, timers | roadmap | P2 |
| D5 | `select` over channels; non-blocking send and receive; mutexes, atomics, condvars; cancellation | `concurrency.md` | P2 |
| D6 | Doc comments that a tool extracts | `lexical-structure.md` | P2 |
| D7 | The `json_parse` and `json_serialize` benchmarks over `std.json` | `benchmarks.json`: `unsupported` | P2 |

### Tooling

| # | Gap | Evidence | Pri |
|---|---|---|---|
| E6 | Editor leftovers. Go-to-definition on an inline struct lands on its field. `t.0.1` is coloured as a float. The snippets use the old spellings. There is no outline entry for an inline struct. Hover and rename on `$` temporaries are untested. Editor support for B3–B6 and A4 is unchecked past the index | the 2026-11-11 editor pass | P1 |
| E2 | A linter for programs (`prismio gate`'s lint is the compiler's own) | roadmap | P2 |
| E3 | A package registry and version solving | roadmap, KNOWN_ISSUES | P2 |
| E4 | WebAssembly past IR (blocked on a libc) | roadmap | P2 |
| E5 | An `unsafe` block; borrow-checking for `&` pointers. `&x`, `sizeOf` and `offsetOf` exist (`std/sys/raw.psm`) | `low-level.md`; KNOWN_ISSUES *Language surface* | P2 |

### Docs that are wrong

- `language/index.md`: "there is no dynamic dispatch or trait object". `dyn Trait` works, and `traits.md` documents it.

## Named and default arguments (C3)

Not built. The probes are in `XEFY_PLAN.md` X3.

```prismio
fn text(value: String, size: Int = 14, bold: Bool = false) { ... }
text("a", bold: true)               // size takes its default
```

- **Calls:** `name: value` names a parameter of the callee. Any parameter except `self` can be named, so a public
  function's parameter names become part of its API. Positional arguments come first.
- **Defaults:** `name: Type = expr`. In the first cut a default is a constant: a literal, `none`, a `const`, or a
  variant with no payload. An `inout` parameter cannot have one.
- **Overloads:** a candidate fits when every argument has a parameter and every parameter left over has a default.
  A candidate that needs no default wins, so every call that compiles today resolves as it does now. A generic
  parameter is solved only from the written arguments.
- **Refused in the first cut:** `extern fn`, calls through closures and function types, builtins, `trait` and trait
  `impl` methods, and functions with a pack.
- **Lowering:** sema rewrites the argument chain into parameter order with the defaults copied in. The rewrite must be
  idempotent, because `semaCallExpr` can run twice. Write it as one binding helper shared by
  `semaFindFunctionOverload` and the `mono*` matchers in `src/sema/generics.psm`.
- **Open:** whether named arguments may come in any order (recommended: declaration order first, which needs no
  temporaries), and when non-constant defaults come in (after the first cut).

## Rules for every row

- **New syntax waits for the seed before `src/` uses it.** Teach the frontend, run `prismio seed`, have the
  maintainer commit the seed, then use the syntax in `src/`.
- **Additive changes must not move existing IR.** `prismio suite` should be all `cached K2` on `tests/` and
  `benchmarks/hosted/prismio/`, and `prismio verify` should be green before merging.
- **Lower to forms the back end already handles.** Rewrite in the parser when the rewrite needs no types (every row
  built so far did); otherwise rewrite in place in sema. Avoid new IR node kinds.
- **Each row's change includes:** a `test_` and a `neg_` fixture; for anything owned, a `--verify` run with 0 leaked;
  both doc apps with compiler-checked examples; the language server, `prismio fmt` and both editor grammars.

## Order

1. **D1** (needs the function types built for C2). What is left of C2 is in `CLOSURES_PLAN.md`.
2. **C1 and C4** (`@derive`), then C3, A5 and A6.
3. **The B leftovers (B10–B13), then the P2 rows.**

## Built

Each line is what was built and what it left out. The commit message has the rest.

| Row | What | Commit |
|---|---|---|
| F1, F2, F6 | `==`/`!=` between two optionals is an error; `a.matches(b)` in `std/core/eq.psm`. `(a ?? 0) == (b ?? 0)` stays legal (the fallback is the program's choice) and is documented; generic `Eq` on a scalar `T?` still counts two `none`s as equal | 2026-11-29 |
| E1 | `typeName(x)` and `check --type-of`. A position inside a generic template has no type | 2026-11-29 |
| A8 | `+=` and friends on a field, element, map entry or tuple element, the target evaluated once. Overwriting a `String` field still leaks as `=` does (KNOWN_ISSUES, displaced field values) | 2026-11-29 |
| A9 | `type Name = T`, generic and `private`. `internal` is not checked at a package edge, and messages name the expanded type | 2026-11-29 |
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
