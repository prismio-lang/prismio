# Language gaps, and the plan to close them

Started 2026-11-11; trimmed to the open rows 2026-11-29. What is built is in [Built](#built), one line each.
The commit message is the record of how it was built. Priority: **P0** blocks ordinary programs, **P1** is something
nearly every language has and users hit within a day, **P2** can wait.

A row's **Evidence** is the compiler's answer to a probe (`prismio check` on a small `.psm`) or the docs page that
says so. A failed probe shows only that the spelling tried was refused. Re-run the probe before building a row.

## Open

### Absence handling (F): first, because it is cheap and it is a safety hole

`T? == T?` is `true` when both are `none`. In the sshole bug ([sshhole.com](https://sshhole.com)), musl's `crypt()`
returned `*` on failure, which is also a locked account's stored hash, so `failed == locked` logged a user in.
Prismio keeps the two apart in the type, and then `==` merges them again.

| # | Gap | Evidence | Pri |
|---|---|---|---|
| F1 | `T? == T?` compiles with no diagnostic | `semaBinaryExpr`, `src/sema/checker.psm` (the `TypeKind.OPTIONAL` branch) refuses only `T? == T` | P0 |
| F2 | No comparison that is "equal only when both are present and equal" | nothing in `std/core/option.psm` | P0 |
| F6 | `a ?? 0 == b ?? 0` brings the bug back, and `optionals.md` offers `??` as the safe form | `optionals.md` | P1 |
| F5 | `match` on a `T?` | `optionals.md` "Not in 0.3" | P1 |
| F4 | Flow narrowing after `x != none` | `optionals.md` "Not in 0.3" | P2 |
| F7 | Nothing steers a failure that must say *why* to `Result` rather than `T?` | `optionals.md` | P2 |

**Plan for F1, F2 and F6.** No new syntax, so no seed refresh.

1. A diagnostic on `==`/`!=` when both operands are `T?` and neither is the literal `none`. It says that
   `none == none` is `true` and names `if let` and the F2 method. **Open:** warning or error. Grep `src/`, `std/`,
   `tests/` and `benchmarks/` first: a use in `src/` blocks an error until it is rewritten.
2. The F2 method in `std/core/option.psm`. **Open:** its name (`matches` or `sameValue`). Check it through an
   installed toolchain, because std is read from `stdlib/`.
3. Find out what `String? == String?` lowers to. `generateScalarOptionalCompare` (`src/ir/expr.psm`) covers only
   scalars. If a reference optional compares addresses, that is a second bug: fix it here.
4. Tests: a `neg_` fixture for the diagnostic and a `test_` fixture for the method (equal, unequal, one absent, both
   absent) over `Int?` and `String?`. Rewrite the login reproducer as a pass/fail pair. It was in
   `sandbox/src/main.psm` and has since been overwritten.
5. Docs: in `optionals.md` (both apps), the `a == b` row, the login example, and a caution on `??`.

### Aggregates

| # | Gap | Evidence | Pri |
|---|---|---|---|
| A8 | Compound assignment on a place: `p.x += 1`, `v[i] += 1` | `P3302 … requires a plain variable on the left` (`src/parse/stmt.psm`): the desugaring names the target twice | P1 |
| A9 | Type aliases `type Id = Int` | `P3201 expected a declaration, found type` | P1 |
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
| C2 | A function type `fn(Int) -> Int`; storing or returning a closure; inferred closure parameter types | `closures.md` "Not in 0.3"; `XEFY_PLAN.md` X1 and `SIMPLIFICATION_AUDIT.md` rows 7 and 19 depend on it | P1 |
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
| D1 | Lazy iterator adapters `v.iter().map(f).sum()`. The `Iterator` trait exists (`std/core/iter.psm`), but there are no adapters | `stdlib/vec.md`; needs C2 | P1 |
| D2 | `VecDeque`, a priority queue (a min-heap, O(n) heapify, `peek`/`pop` returning `T?`), a sorted map; `pop`/`removeAt` without `T: Copy` | the `priority_queue` benchmark is `unsupported` | P1 |
| D3 | `wrapping`/`checked`/`saturating` arithmetic; random numbers | nothing in `std/math.psm` or `std/core/number.psm` | P1 |
| D4 | Dates, time zones, timers | roadmap | P2 |
| D5 | `select` over channels; non-blocking send and receive; mutexes, atomics, condvars; cancellation | `concurrency.md` | P2 |
| D6 | Doc comments that a tool extracts | `lexical-structure.md` | P2 |
| D7 | The `json_parse` and `json_serialize` benchmarks over `std.json` | `benchmarks.json`: `unsupported` | P2 |

### Tooling

| # | Gap | Evidence | Pri |
|---|---|---|---|
| E1 | Ask the compiler for a type: `prismio check --type-of <file> <line> <col>` (hover already computes it), and a `typeName(x)` builtin that folds to a literal | nothing in `src/sema/builtins.psm` | P0 |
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

1. **F1, F2, F6 and E1.** No syntax and no seed, and each is the cheapest P0 in its area. They were meant to go
   first and were skipped twice.
2. **A8 and A9.** Both are small, and A8 is a recurring annoyance in `src/` itself.
3. **C2, then D1.** Three plans wait on function types.
4. **C1 and C4** (`@derive`), then C3, A5 and A6.
5. **The B leftovers (B10–B13), then the P2 rows.**

## Built

Each line is what was built and what it left out. The commit message has the rest.

| Row | What | Commit |
|---|---|---|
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
| — | `@test`, `@expect` and `prismio test` (`src/sema/testing.psm`, `src/project/test_run.psm`, `testing.md`) | uncommitted 2026-11-29 |
