# Changelog

This file records what is changing in **0.3.0**, the release being prepared. It does not carry earlier
releases: those are on the [release notes page](https://docs.prismio.org/releases). The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project follows
[Semantic Versioning](https://semver.org/) (pre-1.0, so a minor release may still break things).

## [0.3.0] - Unreleased

### Removed

- `tests/test_runner.py` and `tools/release_gate.py`, wrappers nothing called: use `prismio suite full` and
  `prismio gate`.
- **`std.errno`** (`std/sys/errno.psm`, its `test_372_errno` and its old-path alias). It held the Linux kernel's
  error-pointer convention in the standard library; a program binding that kernel writes the five functions itself.
  `std.sys`'s syscall results are unchanged.

### Changed

- **Breaking: a `[T]` carries its length, and every index into it is checked** (`docs/MEMORY_SAFETY_PLAN.md` §2).
  A `[T]` with no stated length (a parameter and what is bound from one, a `-> [T]` result, a captured array, each row
  of a `[[T]]`) is the pair `{address, length}`. An index outside it read or wrote whatever lay there; it stops the
  program now. `xs.length`, `for x in xs` and the array methods work on it. `extern fn` and `export fn` can no longer
  take or return one (P4133), and an array of owning elements (`[String]`) can no longer be assigned one of another or
  unknown length, which left the old length to be checked against. IR changes only in functions that hold a view.
  The hosted benchmark suite compiles to the same instructions as before (its two changed functions, in BLAKE3,
  have their checks removed by LLVM); a std helper that indexes a view now compares on each access (float
  formatting about 3% slower over 2M values); the compiler's self-compile is unchanged (4.9 s).
- **Breaking: a `Slice` that outlives what it views is an error** (P4129 to P4131, `src/sema/slices.psm`): a read after
  its `Vec` was reassigned or moved, a slice of a local returned, or one kept in a global, a `Vec`, a channel or a trait
  object. Each compiled and read freed memory (neg_523, neg_524; test_522 is what stays accepted).
- **Breaking: `drop` takes only a name that owns its value** (P4132). `drop` of a field, a `match` binder, a global or a
  call's result released the value twice, or left another function holding it (neg_526).
- **Breaking: `allocOf`, `allocZeroedOf` and `reallocOf` answer an owning `std.mem.Block<T>`**, released at scope end or
  by `free`, which consumes it, so a second `free` or a later use is a compile error. `free` of a `Ptr<mut T>` is gone
  (test_527, neg_528).
- **Breaking: a trait's `sink` and `inout` hold through a trait object** (neg_530).
- A `--verify` build stops a use after free: released blocks are held back (64 MiB), a load or store through a typed
  pointer into one stops the program, and so does `free` or `realloc` of an address that is not live
  (`tests/fixture_mem_traps.psm`).
- **Breaking: `==` and `!=` between two optionals are an error**, unless one side is the literal `none`. Two `none`s
  compared equal, so two lookups that had both failed matched; and a `String?`, struct or `Vec` optional compared
  addresses, so equal text answered `false`. `a.matches(b)` (new, `std/core/eq.psm`, `T: Eq`, no import) is true only
  when both have a value and the values are equal. A fieldless enum gets a derived `Eq` when the program writes it as
  `E?` and calls `matches`. `Eq` for a scalar `T?` still counts two `none`s as equal, so `contains(none)` and generic
  code are unchanged.
- A function whose loop reads a scalar optional with `expect` or `unwrapOr` no longer loses that loop's container
  guard, so `isSorted`, `binarySearch` and `sort` on a `Vec<Int?>` or `Vec<Float?>` are among those now guarded. Not
  timed.
- **UMS part 1 (`docs/UMS_PLAN.md`).** Profiles have names you choose and may `inherits` another; `optimization`
  (`none` -O1, `size` -Os, `minSize` -Oz, `balanced` -O2, `performance` -O3) alone picks the level, so `debugInfo` no
  longer forces -O0 and a debug build is -O1; `--profile <name>` on `build`, `run`, `test`, `clean` (`P1148`, `P1149`)
  and `build { defaultProfile }`. `runtime`, `codeModel` and `optimization` take bare built-in enum words
  (`runtime = none`, `RuntimeMode.none`); the 0.2 string works with warning `UMS2730`, a new warning severity that does
  not invalidate a manifest. `UMS2703`/`UMS2704` became `UMS2714`/`UMS2715`; `UMS2608`, `2710`-`2713` are new. A
  trailing comma is allowed in an argument list.
- **`prismio fmt build.ums`** (`ums/format/format.psm`): token-based, comment-preserving, idempotent; `--check`,
  `--write`, `--stdin --ums`, `--fix`; a folder also stands for its `build.ums`; the language server formats `.ums`
  documents and completes profiles, `build` and the bare enum words.
- **A profile is named by the bare word, and `authors` has its own layout.** `build { defaultProfile = release }` and
  `inherits = release`; a string is refused (`UMS2715`) and `fmt --fix` rewrites it. The language server completes the declared
  profiles for both. `fmt` writes two or more authors one per line, keeps a single author as written, and puts no
  trailing comma after the last. This repository's `build.ums` is on the bare word, and the seed is cut after it.
- **Version 0.3.0.** `build.ums` says `0.3.0`; the seed is cut from this compiler and this repository's `build.ums` is on the
  new forms (formatted, `optimization = performance` in `debug`, which now builds the compiler -O3 again).
- **Editor index: a named argument's label and a narrowed read.** `area(height: 3)` records `height` as a reference to the
  parameter (sema dropped the label when it put the arguments in order; `ast/call_labels.psm` keeps it), so hover, go to
  definition, references, rename and the parameter's colour reach it. A read of a name that `if x != none` proved to hold a
  value hovers as `Int`, not `Int?`. Both are checked in the `index` harness test.
- The modifiers `inline`, `noinline`, `hot`, `cold` and `noreturn` still work and now warn (`P4122`) with the tag to
  write. Files of the toolchain's own library are not warned about. `std` and the compiler now write only the tags.
- **PIR's plan runs on every build** (of a file or a project, `aif`, `dump-ast`, `--emit plib`). PIR is a stage of the compiler
  like the AST and LLVM IR, so the leaks stages P2 and P3 close (below) are closed without a flag. `--pir=off`, given to `build`
  or `run` with a source file, to `aif` or to `dump-ast`, leaves the plan out, for comparisons; `--pir=plan` is still accepted
  there and names the default. Measured again 2026-12-08, with everything below in:
  7.9% more instructions, 13% more wall time and 15% more peak memory than `--pir=off`. When it was turned on
  (2026-11-28, `build src/main.psm -o x.ll`, median of 5): **8.7% more instructions** (62.90 G against 57.87 G), 11.7% more wall time (2.97 s
  against 2.66 s) and **16.2% more peak memory** (1,707 MiB against 1,470 MiB). That is over the 5% budget the default was
  held to, and accepted; bringing it under is the last item of `docs/PIR_PLAN.md` §20.5. The compiler's own IR is
  identical with the plan on and off (it releases none of the compiler's values yet) and a fixpoint over two generations. Of
  `tests/` and `benchmarks/hosted/prismio/` five programs' IR moves, all fixtures of the plan (`test_205`, `test_273`,
  `test_399`, `test_406`, `test_407`); the benchmarks' IR is identical, and `--pir=off` emits what the compiler did before
  (up to the standard library's own paths). `tests/` and the PIR probes leak 942 blocks under `--verify` against 4,942 with
  `--pir=off`, 0 violations in both. `test_205` and `test_273` are now held at 0 leaked (10 and 300 before).

- **What PIR covers in 0.3.** `take` at last use and drops on exit edges and `and`/`or` arms; loops and what a
  reassigned local replaces; element view repair; a count for each store of a counted element. `--pir-coverage` also
  prints what each function does with its parameters (`keeps`, `answers`, `exact`); no build reads that yet.
  `witness`, `delegate`, AIF over PIR, the fact engine and the compile-cost cut are planned for 0.4
  (`docs/PIR_PLAN.md` §20.5). PIR generates no code.
- **Moving a `Vec` or struct field, or an enum payload, out of a `Vec` element is refused (`P4140`).** With `let old = slots[k]`, writing
  `Node { edges: old.edges }` or `return slots[0].edges` compiled and read freed memory (also at `1252e51`), because the
  element still released the field. Refused in a struct literal, a field, an element, a global, a `push`, a `sink`
  argument and a `..` base, and in a return where the `Vec` dies with the function; a getter on a caller's or a
  global's `Vec` is unchanged. Change the element in place or store a copy. No shipped source, test or documented
  example used it. A field handed back by a function is not followed (`docs/KNOWN_ISSUES.md`). test_562, neg_563.

### Added

- **A loop-local `[]` keeps its block for the next iteration.** `let mut buf: Vec<T> = []` directly in a loop's body,
  released at the closing brace by the existing escape proof, now hands its block to the next iteration emptied
  (`list_reset`: the elements' releases run, the length goes to 0, the grown capacity stays) instead of freeing and
  allocating again; every way out of the loop frees the kept block. `src/ir/loop_reuse.psm`, `test_570`. A/B on the
  hosted suite (merged compiler against `e2b45ea`, two runs each): geomean 1.0009 over 73 workloads, no workload outside
  its run-to-run noise except `sha256` (0.91x), `transient_allocation` (0.94x) and `strided_memory` (0.95x) on the fast side and
  `trie_search` (1.07x) and `gcd_lcm` (1.09x) on the slow one, none of which has a loop-local `[]`, so read those as
  layout. A 2,000,000-iteration loop that builds a 16-element `Vec` each pass went from 0.07-0.09 s to under 0.01 s.

- **`@unchecked` and `unsafe { }`: an index that is not compared with the length.** `@unchecked` above a function, or in
  front of a loop, and `unsafe { ... }` as a statement, leave the bounds check off an `Array<T, N>` or `[T]` index
  written inside; an index out of range there is undefined, as in C. Everywhere else the check stays. It needs no import:
  the scope is the marker. `Vec` indexing is still checked. Freestanding `quicksort` with `@unchecked` on its partition
  reads 9.39 M instructions, against 11.08 M checked and C's 10.10 M (the benchmark's `quick` now carries the tag, as the
  C and Rust arms index unchecked). Behind that figure is `NarrowWidenedCompare`, a pass for freestanding targets that makes a
  signed compare of two widened counters on their existing 32-bit truncations: the downward scan was five instructions an
  element and is four. The other 19 freestanding workloads read the same counts with and without it. `neg_567` refuses the tag on a struct, a local and
  an `if`; `test_566` and the `unchecked_scopes` harness test check that the compare is gone.

- **Storing a borrowed value is refused (`P4134`).** A parameter that is not `sink`, or a field reached through one,
  cannot go into a struct literal, field, element or global; an element of a borrowed `Vec` cannot go into a literal,
  field or global. It made a second owner that nothing counted, a use-after-free also at `1252e51`. `sink`, a `borrow` field
  or a value of its own are the ways through. Names bound from one and `match` binders are followed; call results and
  `??` are not. A struct of plain data, a `Copy` type and a `String` are copied and not refused. No shipped source was
  left to change after the `borrow` migration.
- **`borrow` struct fields** (`docs/BORROW_FIELDS_PLAN.md`): `borrow notes: Vec<Note>` holds what its caller owns and
  only reads it; `borrow mut notes: Vec<Note>` may also change it, and takes only a value that may be changed where it
  is given. The struct releases nothing of it, no count is added, and it is checked as a `Slice` is: it cannot outlive
  what it borrows (P4129, P4130), and what the field reaches cannot be kept elsewhere (P4135) or, through `borrow`,
  changed (P4136, P4137). A method may return part of what the caller lent, as a getter does; a value that dies with
  the function may not be returned. The field is a `Vec`, an enum or a struct held by pointer (P4138), and not in a
  generic struct yet (P4139). The pinned seed (`375e4ead`, cut 2026-12-08) reads the syntax, and `ums`, `src/` and
  `lsp/` use it where a struct keeps what its caller owns. Compiling the compiler costs the same as before it.
- **`std.iter`: `map` and `filter` take their iterator as `sink`.** The adapter keeps it, so a name passed
  to one is moved: `let m = it.map(f)` ends `it`. A chain such as `v.iter().filter(..).map(..)` is unchanged.

- **`prismio build` and `run` skip a target whose inputs are unchanged** (`src/project/fresh.psm`). Beside each
  output, `<output>.inputs` records the compiler's bytes, `build.ums`, the profile, the steering environment, every
  source and module read (and the paths looked for and missing), native sources and headers, response files, link
  inputs and the output. Anything it cannot vouch for means build; a build that warned leaves no record.
  `PRISMIO_BUILD_CACHE=0` turns it off, `PRISMIO_BUILD_CACHE_TRACE=1` gives each reason. A no-change `prismio build`
  in this checkout takes about 0.2 s (about 20 s before). After a compiler source change the next two builds both
  compile: the second one because the compiler itself changed.
- **Function types.** `fn(A) -> R` and `fn(A)`: a closure or a named function as a value, in a field, a `Vec` or a
  return, composed and called (`f(x)`, `holder.field(x)`, `ops[1](x)`). Compiled by defunctionalization into a payload
  enum per signature, so ownership and release are the enum's. A closure capturing a borrowed value is refused.
- **Closure capture assignment.** A closure that assigns a captured variable works on its own copy, so reading that
  variable in the enclosing function afterwards is an error (P4001). A counter closure nobody else reads is unchanged.
- **Inferred closure parameter types** where a `fn(A) -> R` type or an `F: Fn(T) -> U` bound says them:
  `apply(4, |x| x + 1)`, `o.map(|v| v * 2)`. A bound may name an associated type (`Fn(I.Item) -> B`) and constrain
  one (`I: Iterator<Item = A>`), including through a generic `impl`.
- **Lazy iterators** in `std.iter`: `v.iter()`, `map`, `filter`, and `sum`, `count`, `collect`, `any`,
  `all`. Each wrapped closure still leaks one empty block (KNOWN_ISSUES, a helper that stores its argument).
- **`match` on an optional**: `none` and a name (or `_`), as a statement or a value.
- **Narrowing after a test against `none`**: `if x != none { x + 1 }`, `x != none and x > 3`, the `else` of
  `x == none`, and the rest of a block after `if x == none { return }`. Read as `expect(x)`; assigning ends it.
- `?` on an optional in a `Result` function, and the reverse, say which of `okOr` and `ok` to use.
- **Named and default arguments**: `fn text(v: Int, size: Int = 14)`, `text(1, size: 5)`. Constant defaults;
  methods and generic functions; the call is rewritten into parameter order before overload resolution.
- **Operator overloading**: `+ - * /` and unary `-` on a struct through `impl Add`, `Sub`, `Mul`, `Div`, `Neg`
  (`std.core.ops`, in the prelude); `a += b` follows `+`.
- **`@derive(Eq, Display, Copy, Ord)`** on a non-generic struct writes the `impl`s from its fields.
- **Field defaults** (`x: Int = 3`) and **struct update** (`P { x: 5, ..p }`).
- **Statements before a branch's value** in `if` and `match` expressions; an `if`/`match` that ends a branch is its value.
- **Closure branches and `(fn(Int) -> Int)?`**: `if`/`match` values with closure branches where the function type is
  written, and an optional function type. A function type's result was dropped when a type was copied, which is what made
  closure branches fail with "does not match `fn(Int)`".
- **`wrappingAdd`/`checkedAdd`/`saturatingAdd`** (and `Sub`, `Mul`) on `Int` and `I64`, and **`std.random`** (SplitMix64).
- **Type aliases.** `type Id = Int` and `type Grid<T> = Vec<Vec<T>>`, expanded before checking, so an alias is the
  type itself. `private type` is its file's own.
- **Compound assignment on a place.** `p.x += 1`, `v[i] += 1`, `grid[r].cells[c] -= 2`, `counts[key] += 1`, tuple
  elements and typed-pointer fields. The target is evaluated once; a path starting at a call is still refused (`P3302`).
- **Asking for a type.** `typeName(x)` folds to the written name of `x`'s type (`Vec<String>`, `(Int, String)`,
  `U8?`) without evaluating `x`, and `prismio check <entry> --type-of <file> <line> <column>` prints the type of what is
  written at a position (`P1147` where nothing has one).
- **Built-in tags**, `@name` and `@name(args)` above a declaration or in front of a loop or an `if`
  (`docs/TAG_PLAN.md`). A tag never changes what a program computes; an unknown tag is an error.
  - API lifecycle: `@deprecated`, `@unavailable`, `@experimental` (opt in with `--experimental`), `@since`, `@nodiscard`.
  - Warning levels per declaration: `@allow`, `@warn`, `@deny`.
  - Loop and branch hints: `@unroll`, `@vectorize`, `@interleave` (`!llvm.loop`), `@likely`, `@unlikely` (`llvm.expect`).
    `benchmarks/tags/hints.psm` on an Apple M-series machine, against the same loop with no tag: integer sum
    17.8 ms, `@vectorize(width: 16)` 8.9 ms, `@interleave(8)` 9.5 ms, `@interleave(1)` 70 ms, `@vectorize(never)`
    139 ms; scatter write 95 ms against `@unroll(4)` 49 ms; a short inner loop 16.8 ms against `@unroll(never)`
    221 ms. `@likely` and `@unlikely` moved nothing measurable.
  - `@noalloc`, checked against the memory analysis; `@symbol` on an `extern fn`.
  - `@inline`, `@inline(always)`, `@inline(never)`, `@hot`, `@cold` and `@noreturn`.
  - The formatter puts each tag on its own line. An editor's hover shows `@since` and `@deprecated`.
- **`@test`** on a function: `prismio test` runs each one in a process of its own, with `@test(traps: "words")` for
  one that must trap and `@test(skip: "reason")`. An ordinary build checks tests and leaves them out.
  `prismio test <file.psm> [name...]` runs one file's; a name that is no test target filters a project's tests.
  Test targets without `@test` pass by exiting 0, as before.
- **`@expect("P4xxx", message: "words")`** on a statement of a `@test` function, or on a function, struct, enum or
  global: the checker must report that diagnostic there. It passes the test without running it, fails with `P4125`
  when nothing is reported, and leaves any other error standing. Only the checker's codes can be expected.
- **Expected diagnostics in editors:** JSON severity `expected`; the language server publishes it as a hint with an
  end-of-line inlay hint, and honours `// expect-error:` headers (`check --expect-headers`).
- A program with `@test` functions and no `main` builds into a program that runs them all, so `--verify` and the
  differentials cover test code.
- The compiler's own suite uses both tags. 170 `neg_*.psm` fixtures state their diagnostics with `@expect` (a code,
  the message, and the declaration it is about) in place of substring lines; 155 `test_*.psm` fixtures are `@test`
  functions; nine tag fixtures became `test_450_tag_refusals.psm`. Each conversion was kept only after reporting the
  same diagnostics, or passing with the same output, `--verify` ledger and PIR result as before.
- `tools/lint.py` passes again: each slice-lifetime code (`P4129`-`P4131`) is raised through one function.
- **A view of a `Vec` element reads what is at its index now, however the `Vec` stores it (SPEC §8.4).** A binding of
  `v[i]` where elements are boxed (structs that own memory, and types the analysis counts) kept the pointer it had read;
  it is now the `Vec` and the index, read again at each use, as an inline element already was. **Behaviour change:**
  after `let held = v[0]` and `v[0] = x`, `held` reads `x`; after a removal it reads what moved into the index, and an
  index past the end stops the program. **Fixes a use-after-free** where the element type was counted. A struct held
  inside an element and an element read through a slice follow too (below). Hosted benchmarks unchanged within noise (geomean 0.994 against two baseline runs at
  0.998 of each other; `graph_churn`, the one affected, same time and peak memory). `tests/test_537`; `test_317` and
  `vec_element_replace_probe` now expect the new element.
- **A struct `Vec` element passed to a function that only reads it is the `Vec` and the index there too (SPEC §8.4).**
  **Behaviour change:** where the function, or one it calls, stores over that index, the parameter reads the new
  element, and one whose `Vec` no longer has the index stops the program. This holds for a plain borrow passed an
  element or a binding of one by a direct call, in a function that returns nothing, a number, a `Bool` or a `Char`,
  only reads the parameter's fields or passes it on, and reads no struct or array field held inside it. Any other
  parameter keeps the element it was passed. The choice is read off the program alone, so `--debug` and release agree.
  3 parameters of the compiler's own build take it and none in the hosted benchmarks, whose code is unchanged;
  compiling the compiler costs 0.7% more instructions and 31 MiB (1.5%) more peak memory. `tests/test_538`,
  `test_539`, `test_540`.
- **Fixed a use-after-free: a `Vec` element passed to a function that stores over it.** Where the element type is
  reference-counted (an element also held by a second `Vec`, a module-level `Vec`), `f(v[i])`, with `f` or anything
  it calls assigning, clearing or removing that element, freed what `f`'s parameter named. The call now holds the
  element until it returns; a parameter that is not the view above reads the element it was passed. A `spawn` holds
  it too. Only such calls
  change: 13 in the compiler's own build, none in the hosted benchmarks. A task, and a callee that returns the held
  element, a view into it, or may keep it, leave one struct unreleased. An element stored or returned
  with no call holding it is fixed below. `tests/test_539`, `tests/test_540`.
- **A struct held inside a boxed `Vec` element, and an element read through a slice, follow the index too (SPEC
  §8.4).** `let p = v[0].pos`, `let q = e.pos` for a binding or `for` binder `e`, `let e = v[a..<b][i]`, and
  `for e in v[a..<b]` kept the address they had read. **Fixes a use-after-free** in safe code where the element type
  was reference-counted: a store over the index freed the struct under the binding (the same at the 0.3 tag and under
  `--pir=off`; `--verify` did not see it). **Behaviour change:** such a binding reads what is at the index now, and
  stops the program once the `Vec` no longer has it; an element read through a slice, passed to a function that only
  reads it, is the view there too. A `String`, a `Vec` or a struct the element only points to still keeps what was
  read. No program in `tests/` before these fixtures, in the hosted benchmarks or in the compiler had one of these
  shapes: their IR is unchanged.
  `tests/test_541`, `test_542`.
- **Fixed a use-after-free: a reference-counted `Vec` element put into a struct, a global or a result.** Where the
  element type is counted, `return Box { item: v[0] }` (or an enum payload, or `box.item = v[0]`) took no count of the
  element, and the `Box` gave one back when it died: `v[0]` was freed with nothing stored over it. A module-level value
  and a returned element took none either, and were freed by the next store over the index. Each such store takes a
  count now, also where the element comes through a binding. The same at the 0.3 tag and under `--pir=off`;
  `--verify` did not report it. Where the holder releases nothing (a struct on the frame, a global, a result), the
  element's block is now never released: 4 places in the compiler's own build, none in the hosted benchmarks. Not
  covered: elements of a `Vec` of optional structs (`docs/KNOWN_ISSUES.md`). `tests/test_543`.
- **Fixed a use-after-free: a reference-counted struct read out of a field and held a second time.** `s.push(b.node)`
  followed by `s.clear()` freed the struct `b.node` named, and so did the same read put into another field, a
  module-level value or a result. Such a value is now never released: no count is right while a field's store takes none.
  The compiler's own build and the hosted benchmarks have no such read. Not covered: the read taken into a binding
  first, or chosen by a value `if` or `match` (`docs/KNOWN_ISSUES.md`). `tests/test_544`.
- **Fixed a use-after-free: a `String` something else owns put into a module-level value.** `word = v[0].name`,
  `word = node.name`, `word = s` for a borrowed parameter `s`, or a binding of one of these, named bytes that were
  freed with their owner. The `String` is now copied at the store, and the copy is never released, as nothing a
  global holds is. The compiler's own build has 4 such stores, in 3 functions. `tests/test_545`.
- **PIR covers every function of the compiler** (5,500 of 5,500). A method named like a local, `self.current()`
  beside `let current`, was taken for a call through a function value and left 11 functions out.
- **Fixed a use-after-free: a reference-counted element of a `Vec` of optional structs.** Bound, passed, stored or
  returned, and the index then stored over, it was freed under whoever held it. It is held now. `tests/test_546`.
- **PIR stage P5, first slice: a replaced value that is still read ends with its block.** Where a reassigned local's old
  value, or a view of it, is read later in the block that holds the assignment and nowhere past it, it is released when
  that block is left, instead of never (`tests/test_536`: its two new cases and `fieldViewOfTheOld` release every block;
  0 violations under `--verify`).
- **PIR stage P4: what an assignment replaces (`docs/PIR_PLAN.md` §20.3a).** A `let mut` value that a later `let` takes,
  or takes a view of, is now released at each reassignment when PIR proves the other binding dead by the store
  (`tests/test_536`: 63 -> 33 leaked blocks under `--verify`, 0 violations). **Fixed a use-after-free**: reassigning a
  local released the old value under a field, element or `match` binder still read from it (`let label = node.label;
  node = other()` printed another String's bytes); such a store now keeps the old value. In a function PIR refuses, and
  under `--pir=off`, a local that a view is read out of before an assignment releases none of its values.
- **PIR stage P3, first slice: drops on exit edges (`docs/PIR_PLAN.md` §20.3).** Two shapes codegen alone leaks and PIR
  can prove (`src/pir/drops.psm`). An owned temporary on the right of `and`/`or` that an element is read off, or whose callee may hand
  it back, is released at the end of that arm (`words(i)[0].length`: 300 of 601 blocks leaked, now 0). A binding some `return` carries
  out under another name (`let t = a; return t`) is released on every other path (`test_205`: 10 -> 0). Codegen releases only where it
  released nothing and the analysis says the value is this frame's. The interpreter ends the object at each drop and stops on any later
  use. When the slice landed, four of the earlier programs of `tests/` and
  the probes moved with the plan (`test_205`, `test_273`, `test_399`, `field_out_of_dying_struct`), taking them from 3,635 to 785
  leaked blocks under `--verify`, 0 violations. `test_406` (910 -> 0) and `test_407` (386 -> 146, the shapes that must be declined)
  are in the `pir_plan` check. The view fixed point rebuilds each caller once a round instead of once per view it calls (1,775 ->
  1,375 rebuilds, same PIR; 10.5% -> 8.8% more instructions then, building the compiler). `--pir-coverage`, measured again with references refused (`address of a place`): 4,748 of
  4,759 functions of the compiler (the 11 are indirect calls), all 985 of `std`, 2,402 of 2,528 of the tests' own functions, 282 of 288
  of the hosted benchmarks'.

- **`&x`, `&mut x`, `*p` and `p[i]`: a pointer to a program's own variable** (`src/sema/references.psm`). `&x` is a `Ptr<T>` and
  `&mut x` a `Ptr<mut T>`, of a local, a global, a field, or an element of an array or `Vec`; `*p` is `p.load()`, `*p = v` and `*p += v`
  are `p.store(v)`, and `p[i]` is `p.offset(i)` read through or written through, behind `import std.sys` as `offset` is. A pointer
  to a pointer now loads and stores. They are the existing typed pointers, so a place must hold plain data. `&v[i]` is wrapped in the
  two conditions a raw pointer cannot carry: the index in range, and the element stored inline at the pointer's width
  (`ir_list_element_address`, `list_element_address_fail`). The compiler refuses a pointer to a local that plainly leaves it:
  returned, stored somewhere longer-lived, sent on a channel, spawned, captured, or assigned to a name outside the variable's block,
  following it through `let`, stepping and what holds it; a whole struct cannot be replaced while a pointer made from it may be in
  use. It is not a borrow checker, and the page says what it does not see. **A function that takes an address keeps none of its loop
  facts** (`irFunctionPinsLocals`): every analysis that reads assignments to a name would miss a write through a pointer, so
  its `nsw` marks, range guards, push guards, block copies and tiling are off, and its calls bound nothing in what they call.
  `*` and `&` that start a line and touch what follows are prefixes, so `*p = 1` after an expression is a new statement and a
  product continued on a new line, which has a space, stays one; `fmt` knows. The PIR builder refuses such a function (`address of a place`). `tests/test_404`, `neg_427`-`neg_436`.

- **`process.args[i]` is a view of `argv`, not a copy, and `process.args.overwrite(index, offset, text)` is the one way to change an
  argument.** The view is in a literal's class: it allocates nothing, a `Vec` or a field holds it, nothing releases it, and
  `.clone()` gives a program bytes of its own. `overwrite` tests every condition before a byte moves (an argument at that index, the
  bytes inside its fixed size, no NUL in `text`) and answers `false` having changed nothing. `__builtin_cstring` and
  `__builtin_cstring_at` now set the borrowed bit themselves (`fatBorrowedFromPtr`). A compiler from the committed seed still bootstraps. `tests/args_views_probe.psm`, `args_views`, whose `--verify` ledger shows no leak and nothing freeing `argv`.

- **PIR stage P2, first slice: move at last use (`docs/PIR_PLAN.md` §20.2).** A field or match
  payload read out of a struct or enum that is built here, handed to no call and dead afterwards is moved out of
  it: the slot is nulled and whoever receives the value releases it. Without a take the emitted program is
  byte-identical (checked over `tests/`, the hosted benchmarks and the compiler's own source:
  only `test_273` and the new `test_399` change). Under `--verify` the 900-block leak of a field returned or
  pushed out of a dying struct (`RESEARCH_BUILD_LIST.md` §2.2) and `test_273`'s 300 of 400 are 0. The analysis,
  the oracle (`aif_differential.py`), `prismio aif` and `dump-ast` read the same
  take sites; `pir_verify` checks that nothing uses a taken local afterwards, and `--pir-run` stops if the run
  does.
- **PIR, the middle IR, stages P0 and P0b (`docs/PIR_PLAN.md`).** `src/pir/` builds PIR-H from the checked tree: branch regions for `if`, `match`, `and`/`or` and `??`, loop regions with `break`/`continue` and labels, versioned places for fields, elements and globals, struct and array literals, and value modes taken from sema (a call that may answer a view of an argument is a `view`). Closures called as values, trait objects, tasks, `async`, `region` and `scope` are refused by name. `prismio build x.psm --emit-pir[=<file>]` writes the verified dump; `--pir-coverage` reports covered functions, refusals, ownership counts and a static estimate of values today's code does not release. Neither changes the program. Covered: 4,373 of 4,383 functions of the compiler's own source and all 985 of `std`.
- **PIR stage P1, the interpreter (`docs/PIR_PLAN.md` §14).** `prismio build x.psm --pir-run` interprets `main` over PIR-H instead of building it, with the language's semantics (a struct or `Vec` is a handle, containers and strings are interpreter objects, failures end with the compiled program's message and status), exits with the program's status, and reports on standard error every view read after the place it was read from was written. A program that reaches an unmodelled runtime call or an uncovered function ends with `pir ineligible:` and status 125. `tools/pir_differential.py` runs every test, benchmark and probe both ways and compares output and status. PIR now builds `assert` as a branch (its message is evaluated only when it fails), counts a `repeat` range upwards only, marks an inclusive slice, and records which argument each extra call result hands back.
- **The standard library can be a tree (nothing is moved yet).** `import std.a.b` is `std/a/b.psm` in a checkout and `stdlib/a/b.plib` once installed. A directory with no file of its name is a package: `import app.net` reads every module in `app/net/`, as `import app.net.*` does (a file and a directory of one name coexist, and the import means the file), and `import app.net.connect` selects a declaration from all of them. A path segment that begins with `_` seals the module to the modules under that segment's parent: `app.net._wire.frame` may be imported from `app.net.*` and from nowhere else (`P1122`, ``is sealed inside `app.net` ``), and the library index never offers a sealed module. A library file may begin with a `module` header (`module prelude freestanding`, `module freestanding(runtime)`) and mark the declarations the language depends on with `lang("id")` before a function, struct, enum or trait, or before a `fn` inside a trait; both are only recorded so far (`P3021`..`P3025` for a misplaced or malformed one), and `module`, `prelude`, `freestanding`, `runtime` and `lang` are contextual words in the token tables, the JetBrains plugin included. `tests/test_396_package_import.psm`, `neg_419`..`neg_423`, and the new `std_layout` check in the suite (a faked checkout, so the library's own layout is what is tested). Behaviour-preserving: the IR of the 415 programs of `tests/` and `benchmarks/hosted/prismio/` that build is byte-identical to the baseline's, the compiler's own is a fixpoint over two generations, the suite is 832/832 and the AIF differential agrees on all 19 sources.
- **`const` holds a `String`.** `const CODE = "text"` is a constant, and so is `const ALIAS = CODE`, in any order; the compiler puts the text where the name is used. A `String` is a constant only as a whole: `const JOINED = BASE.concat("cd")` and `const SAME = "a" == "a"` are errors that say what is allowed, and a `const fn` still takes, builds and returns only integers and `Bool`. Strings stay out of the expression interpreter, where an operand read as an integer would be quietly wrong. (`tests/test_395_const_string.psm`, `neg_417_const_string_expression.psm`, `neg_418_const_string_type_mismatch.psm`)
- **Nested structs.** A struct can declare another inside it: `size: struct { w: Int, h: Int }` as a field's
  type, or `struct Limits { … }` between the fields. The inner struct is hoisted by the parser to an ordinary
  struct named `Outer$$name` (shown as `Outer.name`), stored inline in its owner, so ownership, AIF and codegen
  are untouched (`--verify`: 0 leaked). Reached as `Outer.field` / `Outer.Limits` in a type, a literal
  (`Outer.Limits { … }`) or an `impl`; bare `Limits` among the owner's field types. `{ w: 1, h: 2 }` is a
  struct literal wherever the expected type is a struct. Not yet inside a generic struct.
- **Destructuring `let`.** `let Point { x, y: b, .. } = p` binds fields by name; patterns nest
  (`origin: Point { x, y }`), `mut` makes the bindings assignable, `_` skips a field. Rewritten by the parser
  to `let x = p.x`, so ownership is unchanged (a value that is not a variable is held under a hidden name,
  which also checks the pattern's type). Not in `match` arms or parameters.
- **Tuples.** `(Int, String)`, `(a, b)`, `t.0` (and `t.0.1`), `let (a, b) = t`, two to four elements. A tuple
  is `Tuple2`..`Tuple4` from the new `std.tuple`, a generic struct with fields `_0`, `_1`, …; the parser writes
  the spellings, and a file that writes a tuple imports `std.tuple` itself. `Copy` (so a `Vec<(Int, Int)>`)
  and `Eq` (`==` on a tuple). `==` on any generic struct now finds an `impl<…> Eq for Template<…>`.
- **`if` and `match` as values.** `let sign = if n < 0 { -1 } else { 1 }`, `return match (c) { Color.Red => "red", _ => "?" }`,
  `println(if ok { "yes" } else { "no" })`. Rewritten by the parser to a temporary assigned in each branch, typed from the
  first branch (or from the `let`'s type); a branch is one expression, an `if` needs its `else`, a `match` covers every value.
  Refused where it could not run first: after a call in the same statement, in a loop header, in the right side of
  `and`/`or`/`??`, in an `else if` condition, in a closure's expression body and in a global `let`.
- **The `?` operator.** `let n = parse(s)?` is the `Ok` value of a `Result`, or an early `return Result.Err(e)`; on an optional
  it is the value or an early `return none`. The rest of the block runs inside the success arm, so an owned payload stays
  owned. The function must return a matching `Result` (same error type) or optional; refused where it could not run first
  (after a call in the same statement, loop headers, right of `and`/`or`/`??`, `else if` conditions, closure expression bodies).
- **`match` without the ceremony.** `match s { ... }` needs no parentheses around the value, an arm may be a single statement
  without braces (`Shape.Circle => print("c"),`), and an arm may be empty (`_ =>`). The old spellings still read.
- **`if let`, `while let` and `let ... else`.** A name is an optional's value (`if let h = find(k) { use(h) } else { ... }`,
  `while let v = next() { ... }`, `let h = find(k) else { return }`), and a variant pattern is an enum's payload
  (`if let Shape.Circle(r) = s`, `let Result.Ok(v) = parse(s) else { return -1 }`); `else if let` chains with plain `else if`.
  A variable or a field path is read in place (`if let x = x` shadows), anything else is held once in a hidden variable;
  `while let` is a `loop` that tests again on every pass, so `continue` goes back to the test. `let ... else` nests the rest
  of the block in the success branch (as `?` does), and its `else` must leave the block (`return`, `break`, `continue`,
  `panic`), which sema checks. A name pattern on a value that is not an optional says so (with the variant spelling for an
  enum). `if let mut h = ...` makes the binding assignable; `_` as a pattern, and a type annotation on a `let ... else`,
  are refused. `test_390_let_forms` (`--verify`: 0 leaked, 0 violations); compiler IR unchanged for the 361 programs of
  `tests/` and `benchmarks/hosted/prismio/`.
- **Match guards, range patterns and string patterns.** `Shape.Circle(r) if r > 10 =>`, `x if x < 0 =>`, `_ if cond =>`,
  `1..9 =>` (end included) and `10..<100 =>`, and `"stop" =>` (a `match` on a `String`), in statements and in `match`
  expressions. An arm that tests is an `if` over the value and the arms after it are its `else`; a guard on a variant pattern
  is matched twice (once for the guard, once to run the arm), so the guard runs once and a function whose every arm returns still returns on every path.
  A `match` that has any of these ends in an unguarded `_`; a bare name before `if` is a binding. The value is evaluated once.
  A `match` without them is read as before (the IR of the 361 programs of `tests/` and `benchmarks/hosted/prismio/` is
  unchanged). `test_391_match_tests` (`--verify`: 0 leaked), `neg_408`..`neg_411`.
- **Patterns inside a variant's pattern.** `Outer.Wrap(Inner.A(v)) =>`, `Outer.Two(Inner.A(v), 0) =>`, `Outer.Plain(7) =>`, `_` to
  skip a value, any depth, with a guard that sees every name, in `match` (statements and values), `if let`, `while let` and
  `let ... else`. The pattern is matched to find out and again to run the arm, so a failing inner pattern falls to the next arm and
  nothing runs twice; a `match` that has one ends in an unguarded `_`. `_` in a variant's pattern is no longer an unresolved name in the
  editor index. `test_392_nested_patterns` (`--verify`: 0 leaked), `neg_412`..`neg_415`; the IR of the 361 existing programs is
  unchanged.
- **Editor support for the new syntax.** The semantic index nests a struct written inside another under its owner and finds
  its fields by path (`win.size.w`), indexes a pattern's new name (`y: why`), prints a tuple as `(Int, String)` (in hover,
  hints and the compiler's messages), and completes the structs inside `Window.`. The VS Code grammar and the JetBrains lexer
  needed no change; both have tests for the new spellings.

### Changed

- **A `Vec` whose header stays in its function keeps the header in registers** (`ListHeaderPromotion`,
  `runtime/llvm_bridge.cpp`; `PRISMIO_LIST_HEADERS=0` turns it off). A push reads the length, capacity and data pointer
  and writes the length, and after the out-of-line grow all of it must be read again. The pass takes a header apart where
  every use of its pointer is a field access or a call that does not keep it: each field an alloca, written back before a
  call that takes the list, read after one that can change it, then SSA. A list born with an element size keeps it for
  life, so its flat guards fold. More than three growing lists in one function stay in memory. The hosted suite binary is
  270 -> 221 KB. `tests/test_401`, `list_header_promotion`.

- **What a local `Vec` holds, what a checked access says of its index, and what a division says of its dividend are
  facts.** `ir/contents.psm` follows a local `Vec` as it does a local array, its `push` a store; a checked `v[i]` that ran
  puts `i` in range; `let x = a % c` or `let y = a / c` ties `x` and `y` to `a`; `I64` is a fact type; a public function
  in a program takes its parameters' ranges from its calls, in up to four rounds, and a function of one `return` answers
  for its result. A `%` or `/` proved at zero or above is `urem`/`udiv`, and a list access below the shortest length has
  no check. Emitting the compiler's own IR is 20% slower (2.81 -> 3.39 s; `check` is unchanged, and building the hosted
  benchmark program is faster, 0.81 -> 0.71 s). `tests/test_402`, `list_contents_codegen`.

- **A remainder by `2^k - 1` is a shift, a mask and one step, whatever the dividend's sign** (`mersenneForm`,
  `ir/residues.psm`), wherever the facts bound the dividend within 2^(2k - 1) of zero, which is what the return ranges
  above give MINSTD's `(seed * 48271) % 2147483647`. A second version of the same idea, an LLVM pass over the remainders
  that were left, never fired on the hosted suite and was left out. `tests/test_403`, `mersenne_codegen`.

  Header promotion and the two above, measured together against the build with the lock-free channel (Apple M5, AC
  power, `benchmarks/run.py`, equal checksums, 73 workloads): geometric mean 0.924x (C++/Rust control 1.003x), 0.69x of
  C++ and 0.67x of Rust. `vector_iteration` 0.31x, `strided_memory` 0.33x, `branch_mispredict` 0.35x, `random_gather`
  0.44x, `allocation_escape` 0.45x, `vector_dot` 0.48x, `graph_bfs` 0.653 -> 0.382 ms (0.59x of C++ and Rust),
  `vector_growth` 0.66x, `graph_churn_alloc` 28.1 -> 24.2 ms (0.70x of C++), `graph_churn_single` 17.3 -> 15.2 ms
  (0.87x), `graph_churn_full` 60.5 -> 54.3 ms (0.68x), `dijkstra_shortest_path` 0.514 -> 0.461 ms (0.90x). **What it
  cost**: `prime_sieve` 0.43 -> 0.52 ms median of 41 (best 1.09x; 1.10x of C++, where it was ahead), because the same
  if-conversion runs a rarely taken update on every iteration; `string_search` reads 1.04x and the 1 us
  `dead_code_elimination` 3 us.

- **A channel is a lock-free ring, and `graph_churn_transfer` is 0.52x of C++ and 0.63x of Rust.** `chan_send`/`chan_recv`
  and their copying forms took a pthread mutex and signalled under it per message, so a pipeline stage spent more of its
  time in the lock and its conditions than in its work. Now it is Vyukov's bounded queue, with a stamp in front of each
  message so that one cache line carries both; the lock and the conditions are only for sleeping, after a short back-off.
  A publish makes no system call when nobody sleeps. A thread leaves a slot alone for a moment after finding it not
  ready (two spins a slot, up to 128), since a look takes the slot's cache line from the side about to write it. A thread
  sleeps only when the ring is really empty or full: one wake-up per publish is not enough when positions are published
  out of order, and a receiver could sleep beside a queued message. A capacity of 1 needs the stamps doubled, or "full
  for this receiver" and "empty for the next sender" are one value; `tests/test_400` covers it with four senders, three
  receivers and capacities 1, 2, 3, 7, 16 and 100, and is clean under ThreadSanitizer over 20 runs. Apple M5, AC power,
  medians, equal checksums: `graph_churn_transfer` 26.52 -> 14.93 ms wall, 65.9 -> 45.8 ms CPU (C++ 28.51 / 73.2, Rust
  23.89 / 61.5), **`channel_pipeline` 2.62 -> 0.510 ms wall, 5.5 -> 2.6 ms CPU, 0.18x of C++ and 0.23x of Rust**,
  `graph_churn_full` 74.0 -> 60.3 ms wall, and 20,000 round trips 67.1 -> 6.8 ms at capacity 1 and 66.6 -> 25.2 ms at
  capacity 64.

- **The standard library is imported by domain.** What the language's own syntax uses needs no import: `String` and its Unicode methods, `${}`, `Vec`, `HashMap`, `T?`, `Result`, tuples, `??`, and the core traits, `Display` included. Everything else is one import, `std.<domain>`: `std.io` now holds printing (builtins, wide numbers and any `Display` type) **and** standard input; polling is `std.task.poll`; JSON is `std.json`; volatile access, atomics, ports, assembly, errno and system calls are `std.sys`. A library package is read lazily: `import std.io` merges only the parts a file's own names ask for, so a program that only prints compiles as it did (hello world's IR is identical; `check` 6.6 ms to 6.8, `build` 37.7 to 38.0, median of 15 with `std` read from source; a program reading input 14.5 to 14.8 and 72.0 to 72.9, same binary size). `prismio library-modules` lists what the library can be imported as, for the language server. `prismio gate` passes 14 of 14, the suite is 833/833 and the AIF differential agrees on all 19 sources. The parts say `module part` and cannot be imported by name (`P1138`). The prelude is always on and `--prelude` is gone. The 0.2 paths that moved still resolve for one release with `P1135`; paths introduced since 0.2 (`std.core.map`, `std.fmt.*`, `std.io.input`, `std.io.poll`, `std.encoding.json`) do not. `HashSet` needs `import std.set`, and a program without it is told so (`P4001`). Maps and sets are packages of their own, `std.map` and `std.set`, each holding its hash table (`std.map.hash`, `std.set.hash`) with room for other kinds; `import std.map` and `import std.set` take all of one. `Vec` and arrays are `std.core.vec`, and the lazy iterators are `std.iter`. There is no `std.collections`. `import std.vec` still resolves with `P1135`, and `import std.map` is a real import again, needed by nothing.
- **`std.string` is a folder of parts, and the `Iterator` trait is `std.core.iterator`.** The 3,000-line `std/string.psm` is nine files under `std/string/` (`basic`, `search`, `edit`, `casing`, `split`, `convert`, `builder`, `utf8`, `methods`); a program imports `std.string` as before and reads all of it, and a part cannot be imported by name (`P1138`). Helpers shared between the files are `internal` to the folder, so `std.fs`, `std.process` and `std.unicode` call the public methods instead. The trait's module was `std.core.iter`, one letter from the adapters' `std.iter`. Hello world's IR is identical and a string program's differs only in an install path; median of 15, packaged the same way: `check` 6.3 to 6.4 ms (hello) and 15.0 to 16.6 ms (string program, nine files read for one), `build` 40.8 to 41.4 and 342.7 to 344.1 ms.

- **Lang items: the compiler asks the library for what it needs by marker.** `std` declarations the language depends on carry `lang("id")` (`Result`, `optionCoalesce`, the tuple types and constructors, `Eq`/`Ord`/`Iterator`/`Copy`/`Key` and their methods, `HashMap`/`HashSet` and the functions `for` and the literals lower to, `vecOf`, `vecFilled`, `intText`, the print family, `show`, `toString`, the `asm`, `offsetOf`, `cString`, `functionAddress` and port wrappers, `AtomicOrder`), `src/common/lang_items.psm` is the list of ids, and the sema, IR, index and driver sites that spelled those names or the modules `std.option`, `std.raw`, `std.string`, `std.tuple`, `std.math` and `std.display` ask for the item instead. A library that calls its equality trait `Same` and its pair type `Pair` is the library (`std_layout` builds one). The parser, which runs before anything is read, writes `$lang.<id>` for `Result`, the tuple types and `show`, and the driver names them after the merge; a tuple's automatic import is the module the library says declares the tuple type; an item the merged library lacks is `P1124`/`P1125` ("this syntax needs `import ...`") and the library index names the module and the declaration for the messages. An `impl` member may carry `lang("id")` as a trait member does. Behaviour-preserving: the IR of the programs of `tests/` and `benchmarks/hosted/prismio/` is byte-identical to the step-0 baseline, gen1 and gen2 emit identical IR, the suite is 832/832 and `prismio gate` passes. One editor change: `Option`, a name nothing declares, is no longer a built-in type to the index.
- **The compiler asks where a file came from, not what its module is called.** The eleven tests of the form "the module name starts with `std.`" and `semaFileIsStandardLibrary`'s 17 callers are two questions with their own functions in `common/source_files.psm`: `fileFromLibraryRoot(file)` (pruning, the AIF layout fix, the range trace, overflow checks, the editor's user files, a library declaration versus the program's) and `fileHasIntrinsics(file)` (`__builtin_*`, raw pointer steps, the internals of `T?`). A file is the library's when the driver read it from the toolchain's library root, or when it is the entry of a build asked to compile a library module (`--module`); a `std/` directory beside a program that is not the library's no longer makes its files the library's. The overflow exemption is the same test (a library module is built without the checks, as the toolchain builds it). Behaviour-preserving: the IR of the programs of `tests/` and `benchmarks/hosted/prismio/` is byte-identical to the step-0 baseline, the compiler's own is a fixpoint over two generations, the suite is 832/832 and `prismio gate` passes.
- **Packaging the library left the compiler.** `prismio build <module.psm> --emit plib --module <name> [--target T]... [--freestanding-target T]... -o x.plib` writes a whole compiled module in one process: the source as its interface, its `module` header and lang items as metadata (PLIB v4), and a code section per target, normal and `--verify`; a freestanding target gets a section only when the header says the module is freestanding (the freestanding modules of `std/` now carry `module freestanding` or `module freestanding(runtime)`). A target may declare `after { run(...) shell(...) }` steps, run once it is built, with the bare word `output` for the file just built (`UMS2117`, `UMS2118`). This checkout's compiler targets run `tools/toolchain_layout.psm`, the one place that says what a toolchain carries (runtime bitcode, freestanding sources, `std/` precompiled, cached by content), and `tools/package.py` runs the same tool; `tools/bootstrap.py` copies `std/` as source into the `stdlib/` beside a bare generation. `std.*` resolves from the `stdlib/` beside the running compiler and nowhere else (a program's own `std/` directory, and the walk up to a checkout, no longer answer for it); a module checked or emitted on its own (`--module`) reads its siblings from its own tree. Removed from the compiler: `compiler_emit_local_toolchain`, `emit_stdlib_plib`, `emit_plib_section`, the runtime module list, `PRISMIO_LIBRARY_MODULE`, the checkout probes and the Python PLIB writer (three C functions the old seed called stayed as stubs until the seed was refreshed after step 6, and are deleted now). A `--freestanding` build for a triple the toolchain has no section for compiles the module from the source its PLIB carries. **A change that needs new `std` and `src/` together** (a function added to `std/` and used by the compiler in one step) cannot be built by a project host whose `stdlib/` predates it: `prismio bootstrap --promote` takes it. `--emit plib` and `--internal-file-hash` are new; `P1126`..`P1129` and `P1131`..`P1134`. Also fixed: since step 2 every build merged all 33 library modules, because asking a `.plib` for a lang item registered it as imported (hello world built 13 ms slower than before step 2); and a toolchain built by a project without `SDKROOT` in the environment left the macOS `SDK Version` out of the runtime bitcode (the pre-SDK-27 allocator, about 2x slower allocation). Behaviour-preserving: the IR of the corpus matches the previous compiler's apart from the library's directory, gen1 and gen2 emit identical IR, and the host `.plib` and runtime bitcode are byte-identical to the previous packager's from the same sources (all 33 modules, host and `aarch64-unknown-none-elf`).
- **A module's header says what it needs, and every import checks it.** `module freestanding` links nothing, `module freestanding(runtime)` needs the runtime's allocator, and no header means hosted; a module may import only modules that need no more than it does (`P1130`), whether it is the library's or a program's own. A `--freestanding` program is refused a library module whose header is not freestanding (`P1094`, as before), and the freestanding runtime is linked when one it imports needs it. This replaces the module lists the compiler kept (`freestandingSafeModule`, `freestandingNeedsRuntime`); the `std.core` modules-to-be also carry `prelude`, which nothing reads yet. `std.number_text` is hosted: it was listed as freestanding but imports `std.io`, so a freestanding program could never import it. A `--freestanding` program can now write a tuple (the library index that names the tuple module was switched off for freestanding builds). The editor completes library imports from the `stdlib/` tree, nested modules included and sealed (`_`) ones left out. Behaviour-preserving: corpus IR identical to step 4's, gen1 and gen2 emit identical IR.
- **The standard library is a tree.** `std.option`, `std.tuple`, `std.eq`, `std.ord`, `std.iter`, `std.copy`, `std.default`, `std.key`, `std.vec` and `std.map` are `std.core.*`; `std.raw`, `std.asm`, `std.port`, `std.syscall` and `std.errno` are `std.sys.*` and are never offered as an import fix; `std.json` is `std.encoding.json`; `std.display` and `std.number_text` are `std.fmt.display` and `std.fmt.number` (`import std.fmt` reads both); `std.input` and `std.poll` are `std.io.input` and `std.io.poll`; the Unicode tables and the Float text code are sealed (`std._unicode.case`, `std._unicode.properties`, `std._fmt.float`). **The old paths still resolve for one release, with a warning** (`P1135`, ``std.option` is now `std.core.option``). Two parts of the plan are not done, because each failed its gate: `std.io` stays one file (as a folder, every printing program compiled the input module too and its IR changed), so input is `import std.io.input`; and `std.unicode` stays a public module with its methods (declared on `String`, every String program read the width and grapheme tables: `check` 11.1 to 14.6 ms, hello world's 5.9 to 14.4 ms). `unicodeVersion()` is in `std.unicode`. Helpers `std.string` shares with the other folders (`strClone`, `strFromInt` and kin, `str_with_capacity`) and the Float text functions became `public`, since `internal` now spans one folder. The nested fixtures under `tests/sealed/` were ignored by git and are tracked now; the release gate also builds the tree with the seed-built compiler. Behaviour-preserving: of 367 corpus programs, the 359 that build link to the same instructions before and after (the other 8 build with neither compiler), and their IR is identical apart from the renamed paths. *(The public paths and the `--prelude` flag described here were replaced before release by "The standard library is imported by domain" above.)*
- **A lazy prelude, behind `--prelude`.** With `prismio build`, `run`, `check` or `aif` given `--prelude`, a name that neither the program nor a module the file imports declares may come from a library module whose header says `prelude` (`std.core.*`): a `Vec`'s `sort`, a vector or map literal, `??`, `Eq` and the other core traits need no import. Only the names a file looks up merge a module, and the file then sees it as if it had written the import. The program's own functions, types and traits win; its own methods do not hide a library method of the same name, since a method answers only for its receiver. `std.io` is not in the prelude. Which modules are the prelude is read from their headers; the compiler names none. **Off by default.** Measured: hello world's IR is identical with and without it; AIF sites and binary sizes of the five baseline programs are unchanged, and build time is within 2% in alternating runs; a program with its `std.core` imports removed links to the same instructions as with them; every corpus program that builds without it builds with it, two of them gaining only unused `declare` lines, and the compiler's own IR is identical. Not covered: a project build (`build.ums` has no setting for it), and a name the program's file already gets from an imported module keeps meaning that one. *(The public paths and the `--prelude` flag described here were replaced before release by "The standard library is imported by domain" above.)*
- **Five diagnostic codes that two to four different errors shared have their own numbers.** `P3017` (tuple type, tuple value, tuple pattern) keeps the tuple type; the value is now `P3019` and the pattern `P3020`. `P3201` stays the parser's general "expected ..." error; the `_` that comes before other arms is `P3202`, a `match` with a guard, range or string pattern and no `_` is `P3203`, and a `let` with a variant pattern and no `else` is `P3204`. The text of every message is unchanged.
- **A `match` over a fieldless enum must name every variant or end in `_`.** It was legal to name a subset, and the variants left out ran no arm, which is also what happens to a variant added later. It is now `this match does not cover South, West of `Dir`; add the missing arms or a `_` arm`, the error a payload enum already gave. A `match` over an integer is unchanged. To keep the old behaviour write `_ => { }` last. The compiler's own source needed 40 such arms; no program in `tests/` or `benchmarks/` did. (`tests/neg_416_fieldless_enum_match_missing.psm`, `tests/test_394_enum_match_exhaustive.psm`)
- **The `entry` idioms, as methods.** A handle holding the map cannot exist (a parameter is a borrow and may not be kept)
  and a closure cannot name the map it is lent from (a capture is a move or a copy), so the idioms are methods, each one
  lookup: `getOrInsert` and `getOrInsertWith` are `or_insert` and `or_insert_with`; `getOrInsertDefault(key)` is
  `or_default` (a free function over `V: Copy + Default`, so `HashMap` itself gained no bound; the default is stored on a
  miss); `upsert(key, initial, f)` is `and_modify(f).or_insert(initial)` (the counting idiom,
  `counts.upsert(word, 1, |n: Int| n + 1)`); and `modify(key, f)` lends the stored value to `f` in place, so
  `groups.modify(key, |inout v: Vec<Int>| { v.push(x) })` copies nothing where `m[k].push(x)` read a copy, changed it and
  stored it back, copying the `Vec` twice. `modify` is for a `Vec`, a struct, an array or a slice (the types `inout` can
  be); an `Int` or a `String` value uses `update`. `impl<T: Copy> Default for Vec<T>` is new in `std.default`. An
  `inout` parameter of a closure was refused as a change to a `let` (`x.push(1)` inside `|inout x: Vec<Int>|`); it is
  marked now. A Rust-style `m.entry(k).orInsert(v)` spelling is not built: it would be a rewrite to these methods and
  nothing more.
- **`shrinkToFit` on `Vec`, `HashMap` and `HashSet`.** `v.shrinkToFit()` gives back the capacity past the length: a new
  runtime function, `list_shrink_to_fit`, which an empty list answers by letting go of its storage and a small list (whose
  elements share its header's block) or an arena's list by keeping what it has. A map or a set shrinks its columns and its
  probe table to the smallest power of two that keeps the entries at or under half full (never fewer buckets than a new
  one's), which also clears the tombstones; `capacity` reads what is left and the next insert past it grows again
  (`test_map_shrink`, 0 leaked). It is a builtin, so it is in the five name tables, the AIF contract (borrow) and the
  oracle, and the column proof counts it as a store.
- **`Hash` and `Hasher` in `std.key`.** A composite key feeds its fields to a hasher instead of folding them by hand:
  `impl Hash for Point { fn hashInto(self, inout state: Hasher) { state.writeInt(self.x); state.writeInt(self.y) } }`, then
  `impl Key for Point { fn hash(self) -> Int { return hashOf(self) } ... }`. `Hasher` has `writeInt`, `writeWide`,
  `writeBool`, `writeChar` and `writeString`; `Hash` is implemented for the integer types, `Char`, `Bool` and `String`, and a
  field with its own `Hash` is asked with `self.at.hashInto(state)`. It is additive (`Key` is unchanged) and costs nothing: a
  1,000,000-key hashing loop is 6 ms folded by hand and 6 ms through `Hasher`, and a 360,000-key `HashMap` workload is 51 ms
  either way. A single word still hashes as `keyMixInt(word)`, so the identity locality of small ids is untouched. A
  `HashSet` that owns its keys is not built: moving a key in saves about 4 ns an insert, and `get` returning the stored object
  is shared ownership, which the language does not have (`test_hash_hasher`; the numbers are in the developer docs' performance
  decisions).
- **`make().names.length` and `make().name.length` release the struct.** The length of a `Vec` or `String` field of an
  owned temporary struct is read by an early return that skipped the release a call argument gets, so the struct leaked
  wherever it could not be bound ahead of the statement, on the right of `and`/`or` (`test_owned_temporary_scalars`).

- **HashSet grows up.** `for key in set` visits every key (lowered to `count` and std.map's `hashSetKeyAt`, which is
  not API: a set promises no positions, so it has no `keyAt`). New: `get(key) -> K?` and `take(key) -> K?`
  (copies of the stored key, because a `Key + Copy` set cannot hand out the one it keeps; interning waits on the
  ownership work), `toggle(key) -> Bool`, `retain(f)` (survivors keep their order), `reserve(additional)`, and the
  set algebra: `union`, `intersection`, `difference`, `symmetricDifference` (each a new set, operands untouched),
  `isSubsetOf`, `isSupersetOf`, `isDisjoint`. `insertAll`, `removeAll` and `retainAll` take a `HashSet<K>` or a
  `Vec<K>`, and are safe with a set and itself. `length` is `count`, and `capacity` is new, and so is `shrinkToFit` (below). The new `test_set_api` runs under the `--verify` ledger with String keys:
  0 live bytes.

- **A HashMap holds owned values (breaking for struct values).** `HashMap<String, String>`,
  `HashMap<Int, Vec<Int>>` and a map of structs that own a `String` compile and read 0 leaked, 0 violations under
  `--verify` (`tests/test_map_owned.psm`, held to it by the ownership probes). `V` is now bound by `Copy`, as `K` is by
  `Key + Copy`: the map stores `copyOf` of what it is given and every reader (`get`, `getOr`, `m[k]`, `take`,
  `set`'s previous value, `getOrInsert*`, `values()`, `keyAt`, `valueAt`, a `for` loop) answers a copy, so no view of a
  stored value leaves the table, which is what lets the escape analysis keep releasing it (the 2026-08-29 attempt
  returned the stored element and leaked every value). `getOr` copies its `fallback` too: returning the borrowed
  parameter leaked and failed a `--verify` fact. Scalars are unchanged (`copyOf` is the identity): the update loop
  times 39.2 ms (39.1 before) and remove-and-reinsert 45.7 ms (46.7). `impl Copy for Ptr` and
  `impl<T: Copy> Copy for Vec<T>` are new in std.copy. A struct value must write `impl Copy`; without it the error is
  *`Report` does not implement `Copy`*.
- **A displaced or removed element is released at the store, for any private `Vec` field the compiler can prove.** A value
  replaced by `set` or `m[k] = v`, and a key or value removed by `remove`, `take`, `retain` or `clear`, used to be parked
  until the map died, as a removed `String` key always was: 20,000 replacements of one value peaked at 749 KB. The
  checker released a displaced element at once only for a fresh local `Vec`, and a `HashMap`'s two columns on a promise
  `std/map.psm` made and it trusted by name. It is now a proof (`src/ir/columns.psm`): a private `Vec` field of owning
  elements is a *closed column* when the module uses it only as the first argument of a list builtin, every `list_get` of
  it is consumed where it stands (a `copyOf`, a call that answers a scalar or a new value and keeps nothing, a scalar
  read, or a `let` with no store in its scope), and no call a view is live across can store into it (a call graph over
  the module). That covers a `HashMap`'s columns, a `HashSet`'s, and any user struct's: 200,000 replacements of a
  `Vec<String>` field peak at 551 bytes where they parked 8.4 MB (`test_388_closed_columns`; `test_389_open_columns`
  holds the uses that must keep parking: a view read after the store, the column passed on or iterated while stored into,
  a view handed to a function that stores, a `public` field). `PRISMIO_COLUMN_TRACE=1` prints each column's verdict and the
  use that kept it open. The map update and removal loops time the same (18 and 14 ms against 18 and 14, same std) and
  `test_map_owned` compiles to the same machine code. Writing the proof found the promise broken in `std/map.psm`:
  `values()` of a `HashMap<String, Vec<Int>>` pushed each stored `Vec` itself into its result (5 leaks and a failed
  `--verify` fact), and `HashSet`'s `retain`, `insertAll`, `removeAll`, the set algebra and `for key in set` handed views
  to callees that may mutate the set; all take copies now. A column used with `pop`, `removeAt`, `sorted` or another
  `std.vec` function, or whose field is `public`, still parks (KNOWN_ISSUES).
- **Owned temporaries that leaked are released.** A String field compared in place (`make().name == x`, also on the
  right of `or`); a scalar element read off an owned `Vec` on the right of `or` or in a `while` (`ints()[0] < 3`); a
  String, `Vec` field or element read in a statement head (`let n = make().name`, `println(strings()[1])`), which is
  bound ahead of the statement like a hand-written `let`; and a String element compared in place
  (`strings()[0] != x`, also right of `or`). A struct literal written inline as the argument of a Prismio function, whose
  type owns something (`dup(Person { name: word(1), age: 1 })`, `people[k] = Person { ... }`, `[Person { ... }]`), is
  bound ahead of the call: per-type field keys left its owned field with no owner. An enum value, a builtin callee
  (`push` builds the struct in the list's slot) and a pure-scalar struct are left as they were.
- **A map literal with a computed owned key or value is a producer, however many entries it has.** `{ word(1): word(2) }`
  is one `mapEntriesN(k0, v0, ...)` per run of twelve entries, merged by `mapMerge` (std/map.psm), as a Vec literal is one
  `vecOf`, with each argument released after the call and the map owned wherever it lands. It leaked the values in a
  `let`, and the whole table through the old `mapPut` chain in a struct field or a `return`; both read 0 leaked now,
  and so does a literal of thirty (`test_map_long_literal`: 12 of 13 values leaked before). A later run's entry
  replaces an earlier one with the same key, as the chain of `set`s did; the backend nests calls 64 deep, so a literal
  holds 768 computed entries. A literal whose entries are literals, names or scalars is still one `mapFromEntries`.
  `mapPut` and `mapPutAll` are deleted.
- **HashMap's storing API, and the free-function twins are gone (breaking).** `m[key] = value` now inserts or
  replaces (a generic struct's `set` is found the same way `at` always was), so reading and writing are three
  different operations: `m[key]` panics on a missing key, `m[key] = v` stores, `m.get(key)` answers an optional.
  `m.set(key, value)` now answers the **value it replaced** (`V?`, `none` for a new key) in place of a `Bool`; the
  new `m.insert(key, value) -> Bool` stores only a new key and says whether it was new, as `HashSet.insert` does.
  New: `getOrInsert`, `getOrInsertWith` (the factory runs on a miss only), `update`, `take`, `retain` (survivors
  keep their order, one rebuild of the probe table), `reserve(additional)` and `capacity`. `length` is `count`
  and `has` is `contains` on `HashMap` (and `length` is `count` on `HashSet`). `clear` is specified to keep the
  capacity. `mapSet`, `mapGet`, `mapGetOr`, `mapHas`, `mapRemove`, `mapClear`, `mapIndexOf` and `mapUpdate` are
  deleted; `for (k, v) in m` lowers to `count`, `keyAt` and `valueAt`. `mapLen`, `mapKeyAt` and `mapValueAt`
  went with the seed refreshed from this compiler (they were only there because the old seed's loop lowering still
  emitted them). Measured
  against the previous std on the same compiler: the `m.set(k, m.getOr(k, 0) + 1)` loop 39.1 ms (was 41 ms; `set`
  is `inline(always)` because returning the previous value otherwise cost it 20%), remove-and-reinsert 47 ms (was
  50 ms).

- **A float loop reduction may be summed in any order.** A `Float` or `F32` local declared outside a loop that the
  loop only updates as `x += e`, `x -= e`, `x = x + e` or `x = x - e`, with `e` not reading `x`, has those adds
  emitted `reassoc` (the one flag the vectorizer needs to split a sum into SIMD lanes; `nsz`, `nnan` and `ninf`
  are not set, so NaN, infinities and signed zeros are untouched). The `fmuladd` of `sum += a[i] * b[i]` takes it
  too. Anything that reads the accumulator for another purpose keeps sequential order: Kahan summation,
  time-stepping, `sum = sum * 0.5 + x`, a global, a field, a name the loop rebinds. Products are not reductions.
  C++ and Rust both promise sequential order, so the same plain loop stays scalar there. In the hosted suite:
  `numerical_integration` 1.1 ms (0.51× of C++, 0.52× of Rust), the new `float_sum` 2.2 ms (0.20×, 0.21×) and
  `float_dot` 4.2 ms (0.33×, 0.37×); built with `--strict-float` the three land on C++ (1.00×, 0.94×, 0.91×). The
  vectorizer's eight partial sums are as accurate or better than one chain (harmonic sum −52 against −414 ulp). The
  same source gives the same bits on one target; different targets can differ in the last bits, as they already
  did through `contract`. `--strict-float` (and `strictFloat` in a manifest's `profiles` block) keeps every float
  add in source order; `PRISMIO_REDUCTION_TRACE=1` prints each marked site. `src/` and `std/` take no mark.
  Developer docs: [Float loop reductions](https://developers.prismio.org/compiler/float-reductions).

### Fixed

- **A `Result` payload matched into an outer `String` was released twice** (also at `1252e51`):
  `let v: String` then `match q { Result.Ok(a) => { v = a } ... }`. Pinned by test_561, which AddressSanitizer fails
  on `1252e51` and passes now.
- **A field or element read out of a call's result and kept was freed under its new holder** (also at `1252e51`).
  With `c` or `v` bound from a call, `return same(c.item)`, `return v[0]` for a `Vec` of structs, and the same value
  pushed, put in a global or given to an outer name compiled and read freed memory, in release builds too. Such a value
  is now released only where every use of its parts is known to stay inside it; otherwise it leaks, unless PIR moves
  the part out (`docs/KNOWN_ISSUES.md`; test_560, `tools/escape_matrix.py`: 0 of 864 programs report). Only test_560's IR
  changes.
- `return t.rows[0]`, from a struct the function owns, answered the element's own bytes, and the caller read freed
  memory (also at `1252e51`). A `String` element of something the function owns is now copied where it is returned,
  put in a struct field, assigned to a field or a global, or given to a name of an outer block, and the copy is
  written into the tree before the analysis runs so that it is released (test_559). The copies codegen made there
  before were leaked, one per pass; a call that hands an element back still leaks its copy
  (`docs/KNOWN_ISSUES.md`). Some returns now copy where nothing was copied before (a `sink` parameter's element, an
  element of a `Vec` another function answered). The compiler's own IR is unchanged.
- A `String` borrowed through a parameter and put into a module-level value through a call, `if`, `match` or `??`
  was stored as the caller's own bytes, and the global read freed memory once the caller let go (also at `1252e51`).
  It is copied now (test_558). A call that may either hand back its argument or build new text is copied either way,
  which leaks the new text when it was the latter (`docs/KNOWN_ISSUES.md`).
- **A vector literal where `Vec<String?>` was wanted built a `Vec<String>`** (`tests/neg_557_optional_vec_literal.psm`),
  which was then read with the other layout; a branch after it failed PIR verification. The literal is refused for the
  optional of anything but a number: start from `[]` and `push`.
- **A vector literal passed to an overloaded name did not link** (`_vecOf` undefined,
  `tests/test_556_literal_argument_instantiates.psm`).
- **A field handed back by a method was released under its owner** (`tests/test_555_returned_field_owner.psm`). With
  `fn all(self) -> Vec<T> { return self.list }`, `h.all()[0]`, `let l = h.all()` and `all(h).length` freed `h.list`;
  also with `--pir=off`, not with `--debug`. A caller no longer owns a result read out of a parameter it still holds.
  One program of the tests moves: `test_191` releases one block fewer (an `err()` payload), and the compiler's own IR
  is unchanged.
- **A closure reading what it captured inside a larger expression** (`tests/test_554_closure_capture_reads.psm`).
  `|x| x + v[1]` over a captured `Vec<Int>` answered wrong values or crashed, `held.n` over a captured struct stopped
  the compiler (`negative struct field index`), and `(maybe ?? 0)` failed LLVM verification; all also at `1252e51`. The
  read was left untyped. The IR of every other test, benchmark and of the compiler is unchanged.
- **A `String` kept past the local that owns it read freed memory**.
  `let o = [..]; return o[0]`, a struct field or an outer binding given `o[0]` or `o.name`, and `same(o[0])` named
  text released with `o`. The text is now copied where it leaves. A returned element, a struct that stays local
  and an outer binding leak their copy (`docs/KNOWN_ISSUES.md`). `drop(o)` with a
  String bound out of `o` still read is refused (P4129).
- **An element argument could point at moved storage.** `h(g.v[0], g)`, where `h` pushes to `g.v`, now passes a copy,
  decided from the callee's source. A call that cannot grow the `Vec`, such as a map probe, copies nothing more.
- **Each profile of this repository is a toolchain of its own.** `debug` and `release` laid their runtime and
  standard library into one shared `.prismio/build/{lib,stdlib}`, so switching profiles rebuilt all of it (about 6 s
  each way; 0.2 s now with nothing changed). They are in the profile's directory. A compiler now looks for `lib/` and
  `stdlib/` in its own directory first and one level up second, and `toolchain_layout` without `--out` writes beside
  the compiler it was given.
- A project's later targets inherited the earlier ones' state: they merged every library the earlier ones had
  imported, and their LLVM types were renamed (`prismio.str.25`), so a target's binary depended on what had been
  built before it.
- **A debug build of a large project failed** with `generated module failed verification` (`-g`, more than 256 source
  files read in one process).
- This repository's `build.ums` builds `release` by default, the output every command runs, and its `debug` profile
  is -O1 with debug info and overflow checks; both had built the same -O3 compiler.
- **A struct stored through a slice index was freed from the stack.** `view[i] = Point { .. }` placed the struct in
  the frame and the `Vec` released that address: a `--verify` violation, and an abort in a release build. It is held
  by the collection the slice views now (test_535).
- **A struct a called function bound was moved to the heap, and one written in the call leaked.** `let q = p`,
  `let p = points[i]`, `for p in points`, `let q = h.point` in a callee each did it. A binding in another function no
  longer raises a value (test_534). In the existing tests, benchmarks and compiler 46 allocation sites moved to
  cheaper storage and none got more expensive; under `--verify` the older test programs leak 5,020 blocks against
  5,021, with 0 violations, and the compiler compiling itself allocates and leaks as before. One shape got worse: a
  new struct stored through `inout` into a reference field now leaks even when the callee also binds the holder.
- **A struct a call returned, assigned into an embedded field inside a callee, leaked** when it owns no memory.
- **The compiler's own build lowers machine code in parallel again.** A module holding any LLVM alias was emitted
  whole, and `export fn` makes one, so the compiler (and any program with an `export fn`) ran its backend on one
  thread. Aliases now follow their function into its codegen partition. Compiling the `prismio` target: IR pipeline
  and machine code 9.0 + 9.0 s before, 6.3 + 3.2 s after; a whole `prismio build` about 26-33 s before and about
  20 s after, on a 10-core M5 MacBook Air. The compiler built this way compiles `src/main.psm` to IR in the same time
  (median CPU 6.65 s before, 6.71 s after, interleaved on a loaded machine).
- A project host stayed untrusted (`P1077`) when macOS gave its volume another device number with the file
  unchanged. The number is still recorded and no longer compared, off Windows.
- `P1077`'s note told you to run `prismio build` even where the host is the `release` output, which that command
  does not write. It names the command that does, and the warning says what it knows: the file is not the one this
  machine last built.
- **A closure that indexed a captured `Slice` or array inside a larger expression produced invalid IR.**
- **A global array of structs passed to a `[S]` parameter crashed** (`SIGBUS`): the table holds the structs, and the
  callee read pointers.
- **A global `[T]` with an initializer had no length**, so `table.length` was refused.
- **A call through a trait object was not analysed**, so a value an implementation kept was released under it, `drop`
  there released it twice and a fresh result leaked. It is analysed as a call of any implementation the program makes
  an object of (`src/aif/dynamic.psm`, test_529).
- **`drop` of a `sink` parameter released the value twice**: the caller released it again after the call. A callee that
  drops on only some paths leaks it on the others (test_525).
- **A module-level `Vec` pushed to from another function could be written outside its block**: the analysis kept a
  location per function for the global (test_511, seen by AddressSanitizer).
- **A bare module-level `Vec`, `HashMap` or `HashSet` is empty**; the first push or store wrote through null (test_515,
  neg_516).
- **A `Vec` of a `repr(C)` struct holding an `Int` before an `I64` read the wrong elements**: sizes were asked before
  the module had a data layout (test_514).
- A list literal passed where a call's parameter is a `Vec` is built as one (test_517); an array is refused as a type
  argument in every spelling (neg_512); a local `const` no longer reads a global that a local hides (test_518,
  neg_519); `T.default()` works where `T` is a generic type (test_520); `x.f` and `x.f()` choose a method of `x`'s type
  before a free generic function, so `import std.iter` no longer hides `HashMap.count` (test_521).
- An error in a generic body says which argument types it was being checked for (neg_513), and a build for a target the
  toolchain has no runtime for says that instead of reporting a damaged installation.
- **A `match` on an enum with one payload variant failed PIR verification** (`P1140`).
- **A recursive type built through a helper was freed twice.** `fn link(next: Chain) -> Chain { return Chain.Link(next) }`
  left the caller releasing `next` as well, for a payload enum or a struct that holds its own type.
- **A reassigned `String` could be freed while something still held it.** `let mut error = ""`, then
  `error = "missing app name"` in a branch, then `return Opts { error: error }` read back as other bytes. A binding
  that copies its literals released the copy at the end of its scope even when a struct field, `Vec`, enum payload,
  tuple or callee had kept it. A binding given a literal or a `+` result now owns it only if nothing else may hold
  it. A binding from any source no longer releases a value that a call handed to another binding (`let again =
  same(text)` before `text` is assigned again) or returned through (`return same(text)`). `--verify` had reported
  the first shape clean. Some values that were freed too early now leak instead
  (`test_453_string_binding_aliased`: 8 blocks; `test_452_string_binding_held`: 1). String-building loops release
  what they released before; of the programs of `tests/` and `benchmarks/hosted/prismio/`, only the two new
  fixtures change their IR.
- **A plain struct held inside something else could be stored by address.** A field of plain data, or a `match`
  payload, pushed or inserted into a `Vec`, kept in a global or returned left the new holder pointing into the old one:
  wrong values, and AddressSanitizer reported overflows and bad frees in safe code (one push of a payload was enough).
  Out of a borrow (a field of a parameter or an element, a payload binder) this is now an error,
  `cannot move a flat struct out of a borrowed value` (`P4116`); a type with `impl Copy` is copied instead, and so is a
  field of a value the function owns, or one handed to a call that returns its type. No place in `src/`, `std/`,
  `tests/`, the benchmarks or either site's examples is rejected. The Python oracle now binds `match` payloads as the
  engine does (it bound nothing), which ends the engine/oracle disagreement on an enum payload matched and stored twice.
  `tests/test_414`, `test_415`, `neg_441`-`neg_446`.

- **A view of an element a Vec stores inline read freed memory.** `let held = v[0]` kept the element's address, and a
  push that grew the Vec freed the storage under it (`held.x` printed 0; AddressSanitizer reports a use-after-free,
  `--verify` nothing). A view is now the Vec and an index, as SPEC §8.4 has it: a binding that holds one looks the
  element up at each read, so after `v[0] = x` it reads `x`, after a shorten and a push it reads what is at its index,
  and past the end it is a bounds error. A binding whose block does nothing afterwards but read and write elements keeps
  the address it took, so those loops compile as before. A Vec that is replaced while an element of it is viewed is kept
  (a leak). Where a view would cross a call it is a copy: a returned element, an argument whose Vec the same call can
  change, and an argument of the type the call returns; an element passed `inout` to a call that can change its Vec is
  refused (`P4115`). The PIR interpreter follows the same rule, and its view hazards are now only about elements stored
  boxed, which still read the element they were taken from (KNOWN_ISSUES, "Element views").
  `v.push(v[0])` of a Vec that had to grow copied from the block it had just moved, in any build where the element
  type was not counted (a `--debug` build): the push now finds its source again. `tests/test_411`-`test_413`, `neg_440`.

- **Integer division and shifts have one defined answer, and the IR never asks LLVM an undefined question.** Before, a
  division by zero answered 0 or died with SIGTRAP depending on the shape, `Int.MIN / -1` died with SIGTRAP, and a shift
  by the width or more answered 0 or the amount modulo 32 depending on whether LLVM could see it. Now: `/ 0` and `% 0` stop
  the program with `runtime error: division by zero at file:line`; `MIN / -1` wraps to `MIN` and `MIN % -1` is 0 (under
  `--overflow-checks` the quotient is an overflow failure); a shift is by the amount modulo the width, Euclidean, so
  `-1` is `width - 1`, at every width including `Int<24>`. A literal zero divisor (`P4113`) and a literal shift amount
  outside `0..<width` (`P4114`) are compile errors; in a generic instance only a negative literal amount is, so `x << 40`
  valid for `I64` still builds for `Int`. The PIR interpreter follows the same rules. Cost: a compare and branch for a
  divisor not proved nonzero, a compare and two selects for a signed divisor not proved clear of -1, and one `and` for a
  run-time shift amount (folded into the instruction on 32 and 64 bits). No check for a literal divisor or a module's
  immutable `let` of one, for an unsigned type beyond the zero one, or where the loop facts bound the divisor. Hosted
  benchmarks, 73 workloads: median 0.999 of the compiler before (C++ and Rust controls 0.999); `binary_codec` was 7.1%
  slower while its immutable-global modulus was still checked, and is level now. `flat_bitset` reads 6% slower with
  identical instructions at a different address. `tests/test_409_integer_edges`,
  `test_410_divide_by_zero`, `neg_437`-`neg_439`.

- **A program that names `F32` no longer compiles the `F16`, `BF16` and `F128` formatters, and `as F32` in the
  compiler's own source links.** `std.core.number` formatted every narrow float with one generic, `floatText<T>`, and
  library pruning keeps every instance of a generic: any program merging the module carried all four, and the `F128`
  one calls `__extenddftf2` and its kind, which the bootstrap link on arm64 macOS does not have (on x86-64 the `F16`
  and `BF16` instances add calls too). There is now one ordinary function per type (`f32Text`, `f16Text`, `bf16Text`), dropped
  when nothing calls it, and an `F128` prints as the `Float` nearest it, as before. `floatText` is gone. A two-generation
  bootstrap from a tree whose `src/` writes `as F32` succeeds from the committed seed. `tests/test_408_f32_only_text.psm`,
  `narrow_float_instances`.

- **A function that returns its parameter no longer lets safe code free a value twice.** `b.push(id(x))` then `a.push(x)` put one box
  under two owners: `--verify` segfaulted or reported a release of a dead pointer, and the returned `Vec`s read freed memory. The same
  held through a method, a generic, recursion, a `T?` return, `o ?? x`, and with both pushes into one `Vec`. The ownership analysis now
  treats the result of a call that may hand back a named argument as a view of it (E-PASS, `src/aifcore/pass_through.psm`, mirrored in
  the oracle), so the value is counted. The cost is leaks where such a result is stored (`docs/KNOWN_ISSUES.md`): `tests/` goes from
  3,618 leaked blocks to 3,630 (`test_185` 4 -> 8, `test_186` 0 -> 8), IR changes in 4 programs (those two, `test_269`, and two
  releases in the compiler that now wait for their `Vec`), and building the compiler costs 1.0% more instructions.
  `tests/test_405_pass_through_two_owners.psm`, 0 violations.

- **The AIF engine and its oracle agree about two containers holding one site again.** The engine counts a move-only value in two
  containers as shared only when some container stores it through a view (since the `graph_churn` work); the oracle still counted
  every site, so one factory feeding two `Vec`s read T2 in the engine and T3 in the oracle. The oracle now applies the engine's
  condition. `tools/aif_differential.py` compares three more sources (`tests/aif_two_vecs_factory.psm`, `test_302`, `test_256`) and
  agrees on all 22, with `--plan` too.

- **A misspelled import was accepted silently.** `import std.nothing`, `import std.io.nothing` and `import util.nothing` (for a module `util` that declares no `nothing`) checked clean, as selections of a name nothing declared. They are `P1137` now.
- **`${}` needed `import std.fmt.display`, and the error did not say so.** Interpolation needs no import. A lang item marked on a trait's or an `impl`'s member is found in the library index, so `P1125` names the module.
- **Selecting a type by name hid its methods.** After `import std.set.HashSet`, `HashSet<Int>()` and `s.count` were refused. A selected type now brings its constructors and methods (test_564).
- **A method of one module hid the same method of another from the prelude.** With `std.string` read, `v.contains(x)` on a `Vec` could not bring in `std.core.vec`.
- **Returning a value unwrapped with `expect` freed it first.** `let s = expect(q); return s` released `q` at the
  `return` (the analysis did not see `expect` as handing its argument back), so the caller got freed memory and
  `--verify` reported a release of a pointer that is not live. It was reachable through `?` on an optional followed by
  `return s`. That `return` counts as returning `q` now (`irUnwrapSource`): `q` is kept on that path and released on
  the others (0 leaked where the payload is returned on one path only).
- **A `match` arm after `_` was invalid IR.** `_` matches everything, so the arms after it can never run, and
  codegen put a terminator in the middle of a block. It is an error now ("comes after `_`"), for an integer, enum
  or payload `match`.
- **A program that never spawns a thread no longer carries the allocator's thread-local setup, or its 16 KiB
  page.** Hello had gone from 33,952 bytes to 51,160 when the slab allocator landed; it is 34,120. Two causes in
  `runtime/lang_runtime.c`: `slab_refill` asked `slab_cache() == &slab_tls`, a thread-local's address against a
  global's, which LLVM does not fold; and the "has spawned" flag was `volatile`, so no read of it folded even
  with nothing left to set it. Either kept a `pthread_once`, a thread key and up to five thread-locals alive,
  which is initialised data, which is a page of `__DATA` on macOS. Over the 337 buildable `tests/test_*.psm`:
  19.90 MB to 14.06 MB (mean 59,062 to 41,718 bytes). A program that does spawn is unchanged (the hosted suite,
  259,704 to 259,800). Run time on the 70 hosted workloads: geomean 0.994 against 1.0005 for an identical-binary
  control; hello builds in 37.8 ms, was 39.9. Windows keeps the `volatile` flag (`Interlocked*` wants it).

- **A `HashMap`, a `HashSet` or any generic struct in a field of a struct is released once, by the struct.** `let flat:
  HashMap<Int, Int> = {}; return Holder { table: flat }` crashed on the first read of the result: `flat` was released at the
  scope exit and the returned Holder still pointed at it. A map literal written in the field
  (`Holder { table: { word(1): word(2) } }`) leaked every key and value (10 of 16 allocations, 2 entries or 27); a
  `Box2<String>` field leaked its contents. The cause was one line in the analysis: `aifFieldTypeName` named the
  declared type of every field with type arguments `List`, from when `List` was the only generic type, so no instance
  (`HashMap$Int$Int`) matched it, the field was never a release point, and a value stored into one kept its owner's scope
  release. It names the constructor now, `fieldReleaseOf` matches an instance of it, and the struct's release calls the
  instance's release function. `test_map_in_struct` holds the shapes (bound, inline, long, a `HashSet`, a generic struct,
  nested, read off a temporary) to 0 leaked, 0 violations.

- `prismio fmt` joined `, ..}` in a destructuring pattern into `,..}`.

### Repository

- **`tools/escape_matrix.py`** writes every way a part of a call's result can leave its owner, one program each, and
  runs them under AddressSanitizer. The AIF oracle now gives a store into a `borrow` field no owner, as the compiler
  does; without it `tools/aif_differential.py` disagreed on `src/main.psm`.
- **The tests run through one engine (`tools/testkit/`; design record: `git show 3df157c:docs/TEST_ORCHESTRATION_PLAN.md`).** `prismio suite
  [profile]` (`smoke`, `dev` by default, `full`, `verify`, `gate`, `release`) runs fixtures and harness tests on one
  resource-aware pool and, in `smoke` and `dev`, skips what a cache key proves unchanged. On a 10-core M-series host
  `full` takes 198 s against the old runner's 429 s (849 tests; `PRISMIO_TEST_JOBS=1`: 805 s), an unchanged `dev` run
  151 s with 735 results cached, and the fixtures alone 4.4 s. The 109 harness tests moved to `tests/harness/`
  (`ums` and `lsp_features` split into scenarios), a suite run no longer touches the project host, and positive
  fixtures' standard output is recorded so that a change in it is reported. `prismio build` gains
  `--emit-deps=<file>` and `--emit-link-key=<file>` (compiler development; `P1144`), and two links of one program to
  one output are now byte-identical with `-g` too. Emitted IR is unchanged (419 programs and the compiler's own
  source, old compiler against new).


- **The sanitizer gate sees the heap again (`tools/sanitizer_smoke.py`).** Since the slab became the default,
  AddressSanitizer never saw a block of 512 bytes or less being freed. A runtime compiled with ASan or TSan now
  has no slab; the tool compiles `std` from source into each program's IR, marks every function
  `sanitize_address` (clang instruments only those, so the program's own reads were never checked), runs the
  ownership probes as well as its four fixtures, and takes more files or directories as arguments. It reports
  the known use-after-free of a held element view across a `Vec`'s growth and no other sanitizer error.
- **Diagnostic codes are named in one registry (`src/common/diag_codes.psm`), and call sites pass the name.** 165 sites in 25 files wrote a `"Pnnnn"` literal and message at the call; now `diag_error_code(DIAG_CLI_CHECK_MISSING_SOURCE, "missing source file")`, with each code a `public const` String there. `tools/lint.py` reads the registry: a name is used at exactly one call site, a code is written once, a code is in the area of the file that reports it (now including `project/`, `driver/` and `fmt/`, which had no area check), no `"Pnnnn"` literal may be left in `src/`, and a registry that parses to nothing fails instead of passing. Messages stay at the call sites. `src/` now needs the compiler to understand `const` of a `String`, so the committed seed has to be refreshed before a bootstrap from it works: `bootstrap/seed.ll` is re-cut and left uncommitted.
- **The compiler's biggest functions are split by family (`docs/SIMPLIFICATION_AUDIT.md`, steps 4-6).** `generateCall` goes from 1,459 to 695 lines and `semaCheckBuiltinCall` from 676 to 18, their builtin chains moved unchanged into per-family functions; `generateStatement`, `semaStatement` and `collectStringsStmt` are `match` on the node kind; and `irFindBorrowedTemporary` returns a struct instead of leaving three globals behind.
- **The compiler's source walks chains and trees through one helper each (`docs/SIMPLIFICATION_AUDIT.md`, step 3).** `chainLength`, `chainAt` and `chainNamed` replace 20 hand-written copies, `astAny` and `astSum` (`ast/nodes.psm`) replace nine identical recursive walkers in `ir/expr.psm`, and the last exact duplicates (`implExists`, `semaMapReset`, three "is this Int in the Vec" helpers) are gone. A sampled self-compile shows none of those walkers in its top frames, so no per-function fact pass was built.
- **187 module-level constants in the compiler's source are `const`, not `let`.** Every one was an external, mutable global; the 15 `String` ones followed once `const` could hold a `String`. The compiler's own IR is byte-identical either way.
- **One owner per fact in the compiler's source (`docs/SIMPLIFICATION_AUDIT.md`, step 2).** Every `compiler_*` extern is declared once, in `common/native.psm` (16 of them were declared in two or three files), the four trait-by-name walks are `declFindTrait`, the diverging-builtin list is `builtinNeverReturns`, and the optional-scalar rows of `index/lowered.psm` are one block per table. No program output changes: all 772 programs in `tests/` and `benchmarks/hosted/prismio/` give the same IR.
- **The editor reports an undeclared `Item`, `Frame` or `Index` as unresolved.** `ixIsBuiltinType` took any two-to-five letter name starting with `I`, `U`, `F` or `B` for a built-in numeric type, so those names were never marked. It now asks `typeIntFromName` and `typeFloatFromName`, which is what sema resolves with.
- **The compiler's own source lost its dead code (`docs/SIMPLIFICATION_AUDIT.md`, step 1).** 43 unreferenced functions, 10 duplicate imports, the `List` copy of every `Vec` row in `index/lowered.psm`, a 16-branch `hexDigit` and `tools/_split_benchmark_modules.py` are gone, and `bitsToVec`/`intsClear` empty a `Vec<Int>` with `clear()` instead of popping one element at a time. Self-compiling `src/main.psm` takes 5.3% less wall and CPU time (1.528 s to 1.448 s median, 21 runs; the A/A control reads 0.1%) and retires 3.8% fewer instructions. The IR of every program in `tests/` and `benchmarks/hosted/prismio/` is byte-identical, so a user program does not change.
- **The language-gaps tests are held to 0 leaked.** `test_390_let_forms`, `test_391_match_tests` and
  `test_392_nested_patterns` are in `ownership_probes` (`tests/test_runner.py`), so a pattern form that stops releasing an
  owned String payload fails the suite instead of passing quietly. `docs/KNOWN_ISSUES.md` records what the work found and did
  not fix: a payload enum built both as a stack literal in an argument and by a function leaks the function's inner payload, and
  why skipping frame sites in the field's release is not sound.
- **`float_sum` and `float_dot` hosted benchmarks** (Prismio, C++, Rust), each 20 passes over 1M doubles, written
  plainly in all three languages. Their values are small multiples of 1/8 and 1/16, so every grouping of the sum is
  exact and the arms agree to the bit whether or not a compiler splits it into SIMD lanes.

### Documentation
