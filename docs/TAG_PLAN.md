# Tags (`@name`) plan

What is still open for tags. What landed is described in the docs (`apps/docs` `language/tags`,
`apps/developers` `compiler/tags`) and in the commit that added it.

## Rules a new tag must follow

- One lowercase word; a negation fuses `no` (`@noalloc`). No underscores, no capitals.
- A tag never changes what a program computes: it is metadata, a hint or a check. Anything
  that changes meaning or a contract with outside code is a keyword (`repr`, `naked`,
  `section`, `align`, `extern`, `export`, `async`, `const`, the ownership words).
- Built in only: an unknown tag is an error. Arguments are positional, then named.
- One tag per line, above what it tags (the formatter enforces it).

## Open now

- [x] **Seed** that reads tags: `d6fe183`. It bootstraps the tagged `std/`, but it still has
      the attribute-table bug fixed after it (`P4121` when one compile emits a tagged `.plib`).
      The next seed cut carries the fix; until then, never ask a seed-built gen0 to emit a `.plib`.
- [x] **Migrate `std/`** to `@inline(always)` and `@cold` (`src/` used none of the old words).
- [ ] **Next release:** remove the old `inline`/`noinline`/`hot`/`cold`/`noreturn` modifiers from
      `src/parse/modifiers.psm`. Their use warns today (`P4122`).
- [ ] **`std` uses `@deprecated`** in place of its "delete after a new seed lands" notes.
- [ ] **`@likely` / `@unlikely`:** the `llvm.expect` call is emitted, but no kernel in
      `benchmarks/tags/hints.psm` moved on Apple M-series. Show a case (x86-64 is untried) or
      remove both. `@unroll`, `@vectorize` and `@interleave` did move (e.g. `@unroll(4)` 95,000 →
      48,600 µs on scatter write).
- [ ] **Editor support:** tag completion in `src/index/complete.psm`; highlighting in the VS Code
      and JetBrains plugin repositories. Hover already shows `@since`, `@deprecated`,
      `@unavailable`, `@experimental`.
- [ ] **`build.ums` key** for opting into `@experimental` (today: `--experimental` or
      `@allow(experimental)`).

## Later

- `@noescape`: checked by AIF's escape analysis
- `@budget(max: n)`: static count of known allocations
- `@realtime`: no allocation, no blocking, no unbounded loop the compiler can see
- `@optimize(size)` / `@optimize(none)` per function
- `@threadlocal` on a global `let`
- `@packed` on a `repr(C)` struct; `@bitfield`
- `@derive(...)`, `@sealed`: once traits are stable
- `@feature("avx2")`, `@target(...)`: needs function multiversioning
- `@interrupt`, `@wasm(export: "name")`: freestanding and WebAssembly targets
- `@requires` / `@ensures`: checked at run time in debug builds, never assumed
- `@tracked`, `@specialize`, `@hidden`, `@alias("oldName")`
- Deprecating a whole module (a module is a file, with no declaration to tag)
