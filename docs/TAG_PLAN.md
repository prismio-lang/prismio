# Tags (`@name`) plan

What is still open for tags. What landed is described in the docs (`apps/docs` `language/tags`,
`apps/developers` `compiler/tags`) and in the commit that added it.

## Rules a new tag must follow

- One lowercase word; a negation fuses `no` (`@noalloc`). No underscores, no capitals.
- A tag never changes what a program computes: it is metadata, a hint or a check. Anything
  that changes meaning or a contract with outside code is a keyword (`repr`, `naked`,
  `section`, `align`, `extern`, `export`, `async`, `const`, the ownership words).
  The build-mode tags are the explicit exception.

## Build-mode tags

`@hosted` and `@freestanding` select declarations by the build mode. They take
no arguments and apply to top-level functions and inherent methods. Untagged
functions in a `module freestanding` or `module freestanding(runtime)` file
are available in both modes. The module header still controls import
eligibility and the allocator tier. Imports at file scope obey that tier.

Two copies of one signature can coexist when one is `@hosted` and the other
is `@freestanding`. A tagged declaration and an untagged declaration of the
same signature conflict in the mode they share. Diagnose both locations and
suggest the opposite tag on the untagged declaration. Mode selection precedes
name lookup and overload ranking. There is no runtime dispatch.

A shared body must work in a freestanding build under its module tier. A
disallowed dependency is diagnosed at the use, with a note and a suggestion
at the declaration. A direct reference to a function excluded from the
current build has a separate availability diagnostic.
- Built in only: an unknown tag is an error. Arguments are positional, then named.
- One tag per line, above what it tags (the formatter enforces it).

## Standard-library ownership

The selected toolchain supplies the implicit `std` package. Its
`std/build.ums` lists exported source modules. Toolchain packaging resolves
that list using UMS and ships `stdlib.index` alongside the module PLIBs.
An exported source with `module part` contributes to the parent module. The
index records that public owner separately from the source path. Prelude and
freestanding tiers still come from module headers.

The compiler grants raw intrinsic access to verified files from its library
or the source snapshot staged by its packaging tool. It also accepts an
exact copy of a selected toolchain's source for standalone inspection.
Overlays keep their module identity and are checked as edited, unprivileged
source. User packages and logical module labels do not grant this access.
The one opt-in is narrower: a file that writes `import __builtin`, in a package with
`builtins = true` in build.ums, may call `__builtin_*` (overlaid or not). It grants
none of the other raw intrinsics, `@lang` or `std.internal`.
Separately, `check --std-source` with `--module std.*`, which the language server passes for a
checkout's std/, reads that tree as the library, buffers included. `check` builds nothing.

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

- [ ] **`@expect` past the checker:** `P5xxx` (`@noalloc`) and parse errors cannot be expected, because the
      rejected code has left the program before those stages see it. Such tests stay `neg_*.psm`.
- [ ] **`@expect` notes:** it matches the error's message, not its notes, so a note is still asserted by an
      `// expect-error:` line.
- [ ] **Fixtures still written the old way** (2026-11-29). `neg_*.psm`: 228 of 401 keep `// expect-error:` lines,
      most because the diagnostic is not the checker's, the asserted words are in a note, the error is inside an
      `impl`, `trait`, `typelist`, `extern` or `codeset` (none takes `@expect`), or removing the declaration breaks
      its users. `test_*.psm`: 224 of 381 keep a `main`, 143 because a harness test reads them, the rest because the
      whole program is the subject or `main` uses `?`.
- [ ] **Test runner:** `assertEqual` with both values in the message, parallel runs, timeouts.
- [ ] **Editors:** run and debug marks on `@test` in the VS Code and JetBrains plugins; see how each draws the hint.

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
- `@tracked`, `@specialize`, `@hidden`, `@alias("oldName")`
- Deprecating a whole module (a module is a file, with no declaration to tag)
