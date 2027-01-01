# Changelog

This file records what is changing in **0.4.0**, the release being prepared. It does not carry earlier
releases: those are on the [release notes page](https://docs.prismio.org/releases). The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project follows
[Semantic Versioning](https://semver.org/) (pre-1.0, so a minor release may still break things).

## [0.4.0] - Unreleased

### Ownership and memory

- **Breaking: reading a value after it was released is an error, `P4145`.** It names the read and the
  call that released the value. A view of it, a struct it is still in and a part of it count too. Such a
  program read freed memory before. Not seen yet: a call through a function value, a value read back
  out of a container, and a value given to a task.

- **Breaking: a `sink` argument belongs to the function it is given to.** Reading it, or a part of it,
  after the call is `P4145` even where the function only read it; pass `x.clone()` to keep it. The
  function releases it on every path it does not hand it on, and so does every implementation called
  through a trait object. Before, one dropped on some paths leaked on the others.

- **Fewer leaks.** The compiler now releases values it used to leave behind: locals owned on some paths
  only, reassigned locals, temporaries, array elements, discarded results, and the original of a value
  copied on its way out. Ten of the twenty-one leak shapes in `docs/pir_impact/leak_shapes` went to 0,
  then the two for `sink` and `dyn` arguments. Over the 421 test programs with a ledger, leaked blocks
  went from 18,642 to 15,883 before that last step. Most of the rest is held by global variables, which
  release nothing. Compiling takes about 6% more instructions, measured before the `sink` change.

- **Fixed:** a temporary given to a `sink` parameter through a trait object did not compile (`P1169`),
  nor did a field of a `sink` struct read after a branch that moved it on another path.

- **`--pir-coverage` names each leak** it finds, with the reason nothing releases it.

### Added

- **Tasks that pause, first part.** `import std.task.runtime`: `let runtime = Runtime()`, then
  `scope(runtime) { spawn f(x) }` runs `async fn`s as tasks on one thread, and `await pause(ms)`
  gives the thread to the others. A task owns its `sink` arguments (a `String`, `Vec`, struct or enum with a payload; not yet an
  optional, an array, a function or a `Channel`), returns nothing for now, and takes at most three;
  not on Windows. Spawning a task costs about 9 ns, a switch 2.5 ns and awaiting a child 0.5 ns;
  a sleeping task takes 58 bytes.

- **`std.net` (experimental).** `TcpListener` and `TcpStream`: `accept`, `connect`, `read` and
  `writeAll` are `async fn`s with an optional `timeout`, awaited in a task or `join`ed in plain
  code. Closing is explicit. Numeric addresses, macOS and Linux (kqueue, epoll). One thread
  echoes about 200,000 messages a second over 100 connections, level with C++ and Tokio; at
  10,000 connections it takes 17 MB where C++ takes 12.

- **Breaking: blocking in a task is refused.** `join` of a thread, a plain `scope` and a channel
  operation in code a runtime `spawn` reaches are compile errors.

- **`join f(x)` of an `async fn` is the call itself**, as `await f(x)` is: it borrows what the
  call borrows and releases the result. It used to move the arguments and leak the result.

- **WebAssembly.** `prismio build --freestanding --target wasm32-unknown-unknown` builds a module
  for a browser or Node: `export fn` is what JavaScript calls, your `extern fn` is what it supplies,
  and `Vec`, `String` and `HashMap` work. `--target wasm32-wasip3` builds a WASI 0.3 program with
  files, printing, arguments, the clock and tasks, run with
  `wasmtime run -W component-model-threading=y`. A release carries both linkers and the WASI C
  library, so neither needs `clang` or anything else installed. Your own C sources (`--native`) still
  need a `clang` that targets WebAssembly. A WASI program cannot start processes, and `F128` does not
  link on WebAssembly.

- **`I128` and `U128`** are named types, the same as `Int<128>` and `UInt<128>`.

- **`std.platform` knows WebAssembly:** `Platform.Web` and `platform.isWeb` for a module JavaScript
  loads, `Platform.WASI` and `platform.isWASI`, and `Architecture.WASM32`. A `match` on either enum
  with no `_` arm needs the new cases.

- **`import __builtin` for library authors.** A target with `builtins = true` in its `build.ums`
  lets its package's files write `import __builtin` and call the compiler's `__builtin_*`
  functions, in projects that use the library too. It grants nothing else. `P1170` and `P1171`
  refuse an import that is not allowed or not written that way.

- **`stdlib = false`: a target with no standard library.** `import std.*` is then `P1172`, and the
  target's own files may declare `@lang` items; a dependency may not. A library named `std` with
  the setting is the standard library itself: `prismio build` in its folder checks every module
  and writes nothing (`P1173`). `std/build.ums` now uses it.

- **`@total` and `@trust`.** `@trust` on an `extern fn` lets a contract clause call it, on your word
  that it has no effects. `@total` requires `decreases` on a function's `while` and `loop`, and on the
  function if it calls itself directly. It proves nothing yet, and recursion through another
  function is not noticed.

- **Contracts on trait methods.** Clauses written on a trait's method hold for every
  implementation, matched to its parameters by position, and for the default. An implementation may
  add `ensures`; adding `requires` is an error. A trait with no implementation has its clauses
  unchecked.

- **Proof vocabulary: `forall` / `exists`, `ghost fn`, `lemma fn`, `prove`.** Specification-only
  code that is type-checked and then erased. A clause that quantifies or calls a ghost function is
  checked at compile time and never run; a `prove` without them runs where contracts do. Ordinary
  code may not use a quantifier or ghost function, and a `lemma fn` only as a statement. No prover
  reads any of it yet. The words remain ordinary names.

- **Contract clauses: `requires`, `ensures`, `invariant`, `decreases`.** A function states what it
  asks of its caller and what it promises, a loop what holds on each pass; `-> total: Int` names the
  result and `old(expr)` is a value as it was on entry. Every build type-checks them and refuses one
  with effects. `--contract-checks`, a project's debug profile and `prismio test` also run them, and
  a broken one stops the program at its line; other builds run nothing a clause says. Nothing
  is proved statically yet (docs/VERIFICATION_PLAN.md). All four words remain ordinary names.
  `prismio fmt` indents the clauses one step under the header they belong to. A `const fn` with
  clauses still works in a constant; contracts are not checked at compile time.
  A local may share a name with a closure parameter or a function a clause calls; only a local
  that would hide a value an `ensures` reads is refused.

- **`prismio init` writes an `AGENTS.md`.** A short file that tells a coding assistant where the
  language guide is, to run `prismio check` after each edit, and the rules that knowing Rust or C gets
  wrong. An existing `AGENTS.md` is left alone; `P1168` reports one that could not be written.
- **`File` in `std.fs`.** An open descriptor for reading and writing any bytes a piece at a time, from a
  file, a pipe or a standard stream: `File.open`, `create`, `append`, `openWith(path, OpenOptions)`,
  `stdin`/`stdout`/`stderr`, then `read`, `write`, `writeText`, `seek`, `sync` and `close`. A failed call
  returns `none` or `false`, and `File.lastError()` says why. Nothing closes a `File` for you.
- **`process.cpuCount` and `process.userName(id)`.** The processors online, and the account name for a
  numeric user id (`none` on Windows).
- **`arm64 { ... }` and `x86_64 { ... }` blocks.** Code compiled only for that processor, like the
  `linux`, `macos` and `windows` blocks, so each can hold its own `asm`.
- **`prismio build` builds independent executables in parallel.** It applies to a project of executables
  with no library target, no dependencies and no `after` steps. `PRISMIO_BUILD_JOBS` sets how many run
  at once; the default is one per processor.
- **Platform-scoped UMS targets (`Platform` enum, platform blocks, and `platforms = [...]`).**
  Added the built-in `Platform` enum (`linux`, `macos`, `windows`) in `ums/model/builtin_enums.psm`
  and `UmsPlatform` in `ums/targets/target.psm`. Manifests can now scope targets either by
  wrapping declarations in `linux { ... }`, `macos { ... }`, or `windows { ... }` blocks inside
  `targets { ... }`, or by setting `platforms = [linux, macos]` (or `[Platform.linux]`) on an
  individual target. String entries are rejected with `UMS2118`. `umsBuildPlanCreate` filters
  targets to those matching the host platform, and `lsp/manifest.psm` provides completions and
  value hints for both forms.
- **Arbitrary-precision integers (`std.bigint`).** Adds `BigInt` (sign-magnitude base-$2^{32}$
  `Vec<U32>` limbs, pure Prismio with no GMP or `Int<128>`/compiler-rt dependency) with
  constructors (`zero`, `one`, `fromInt`, `fromI64`, `fromU64`, `fromString` for radix 2..36),
  conversions (`toI64`, `toU64`, `toString`), truncating division (`divMod`, `checkedDivMod`,
  `rem`) via single-limb fast path and Knuth Algorithm D, bitwise/shift helpers (`shl`, `shr`,
  `bitAnd`, `bitOr`, `bitXor`, `bitLength`), number-theory helpers (`pow`, `modPow`, `gcd`,
  `lcm`), and trait implementations (`Copy`, `Default`, `Display`, `Eq`, `Ord`, `Neg`, `Add`,
  `Sub`, `Mul`, `Div`). Exported as `"bigint"` in `std/build.ums`.
- **`Buffer.readF64LE`/`readF64BE`/`writeF64LE`/`writeF64BE` aliases.** Adds `F64`-named
  methods in `std.mem` alongside `readFloatLE`/`readFloatBE`/`writeFloatLE`/`writeFloatBE`.
- **PIR P6 ownership passes (`settle`, storage agreement, `pir.parts`, `delegate`).** Pass-through
  calls release losing unique-heap struct arguments behind a pointer-equality guard (`PirOp.SETTLE`,
  taking `test_269_struct_pass_through_escapes` from 9 to 7 leaked blocks). Mixed frame/heap bindings
  agree on heap storage (`irRaisedFrameSites`). Signature-driven `pir.parts` replaces the AST walk
  with a conservative fallback to `chainLetsPartLeave`. Field ownership delegation (`PirOp.DELEGATE`,
  `src/pir/delegate.psm`) releases delegated struct fields through generated typed release hooks.
- **The memory analysis now reads PIR (P7).** `src/aif/pir_emit.psm` emits AIF constraints from
  PIR. The change keeps compiler output
  byte-identical: every test, benchmark and probe program, and the compiler's own source, produce
  the same LLVM IR as with the walk. `PRISMIO_PIR_AIF` is gone. Making it the default fixed three
  faults in the opt-in emitter: `??` of a binding and a store through a `Slice` parameter both
  freed memory still in use, and `??` over a call writing back through `inout` lost track of its
  result. `test_602` and `test_603` pin them.
- **PIR covers more of the language.** Functions using trait objects (`dyn`), `region` blocks,
  closure captures, `match` on a non-constant value and `let _` of a `Void` call are now built into
  PIR instead of being refused, so the ownership plan applies to them. The memory analysis also
  reads PIR for `async` functions and ones using `spawn`, `join` or `scope { }`.
- **`--pir=off` and `--pir=plan` are gone**, and so is the syntax-tree walk the analysis used to
  gather its evidence with. Every build follows the PIR plan. A function PIR cannot build is a
  compiler error (`P1169`).
- **Library-defined DSL guards and receiver closures.** A library can declare a tag with
  `@tag("Name")`. Tagged calls receive an implicit typed receiver and a static source key, and
  the library decides whether the body runs. Receiver closures use `fn(using Scope)` and `this`.
- **Trailing blocks and expression defaults.** Pass a final block after a call or omit the
  parentheses when its other arguments have defaults. Named arguments also accept closure blocks.
  Concrete functions can use factory calls and other expressions as defaults.
- **Shared scalar references.** `std.cell.Ref<T>` gives callbacks an independently owned handle
  when they capture state. It provides atomic access to values encoded through `RefValue`.
- **Owned trait objects.** `Box<dyn Trait>(value)` can be stored in fields and vectors or returned
  from a function. Packages share the consumer's dispatch layout. See the
  [library DSL RFC](docs/LIBRARY_DSL_RFC.md).

- **Lazy iterator `take`.** `std.iter` limits an iterator to its first `n` items, stopping early
  when the source is exhausted; zero or negative counts yield no items.

- **Manifest-defined standard-library exports.** The toolchain ships a public module index
  resolved from `std/build.ums`, alongside separate `.plib` modules for lazy loading. Public
  folders use wildcard exports, and implementation modules under `std/internal/` stay private.
  The library target and its package are named `std`, and existing `std.*` imports are preserved.
  From the checkout root, `prismio stdlib` refreshes the release toolchain and
  `prismio stdlib-check` validates and shows the exports.
- **Standard-library intrinsic access follows verified source.** A module name supplied with
  `--module` cannot grant access to the compiler's internal builtins. The library calls them
  only with `import __builtin`, as any package does.

- **Local package dependencies.** `library(...)` targets produce portable `.plib` files. A
  `path(...)` dependency can name a local project or a prebuilt package, and shared transitive
  dependencies are deduplicated under `lib/shared/`. Project builds record the resolved graph
  in `prismio.lock` and support `--verify` for package builds.
- **Public package submodules.** A library target's `exports` list exposes selected modules
  from its `.plib` and supports both module imports such as `import xefy.ui` and selective
  imports such as `import xefy.ui.Button`. Exports accept source files and folders, including
  nested modules. Use a `.*` suffix to export a folder that shares its name with a source file.
- **Hosted and freestanding function tags.** In freestanding modules, untagged functions are
  available in both build modes. Use `@hosted` and `@freestanding` to restrict individual functions
  or provide separate implementations of the same signature. Diagnostics point to conflicting
  declarations and dependencies. `prismio check` accepts `--freestanding` and `--target`.
- **Freestanding math.** Freestanding builds can import `std.math` for integer operations,
  constants, and portable floating-point helpers. Operations that may require libm are hosted-only.

### Changed

- **`prismio dump-ast` is much faster.** It made one system write for every token; it now writes a
  declaration at a time. For the compiler's own source (86 MB of JSON) that is 3 s instead of 83 s,
  with the same output.

- **The memory-analysis check in `verify` and `gate` is about four times faster**, 63 s instead of
  244 s on a 10-core Mac. It runs its comparisons at once, the Python oracle skips joins that cannot
  change anything and runs on Python 3.14 where `python3.14` is on `PATH`, and the dump above is
  faster. It reserves 6 GB of memory where it reserved 2.

- **Breaking: items on one line need a comma.** Enum variants, `codeset` entries, struct fields and
  struct-variant fields end at a comma or a line break. `enum Value { Some Int }` declared two
  variants; it is now `P3028`. Struct-variant fields, which needed commas, may use line breaks.

- **Checking a program takes about half the work.** The type checker searched every declaration,
  language item, import and template for each question, and asked the file system for the same few
  hundred paths tens of thousands of times. `prismio check` of the compiler takes 54% fewer instructions
  (21.3 G to 9.8 G), of the language server 52% fewer (2.36 G to 1.14 G), and completion, which now
  writes only what it offers, 72% and 67% fewer. Diagnostics, the index and the generated code are
  identical.

- **Large programs compile with less work.** The pass that bounds integer parameters searched lists of
  names for every identifier. Compiling the compiler takes 19% fewer instructions (152.9 G to 123.4 G)
  and 18% less peak memory (2.67 GB to 2.18 GB), with identical output.

- **Trait conformance is looked up among `impl` blocks only.** Asking whether a struct is `Copy` walked
  every declaration of the program, for each `return` of a struct among others. Compiling the compiler
  takes about 1% fewer instructions, with identical output.

- **Name lookup no longer searches the whole binding table.** A module-level name was found after
  every local and every other module-level name. Compiling the compiler takes about 4% fewer
  instructions, and another 1% fewer from PIR building fewer functions twice and reading signatures
  once, with identical output.

- **The analysis solver applies a rule again only when something it reads has grown.** Every rule was
  applied in every round, most of them to sets and facts that had not moved. Compiling the compiler takes
  24% fewer instructions (85.1 G to 64.9 G), with identical output.

- **Command help comes from one command table.** The command line, `fmt` and project commands
  share a declarative argument parser.

- **Status lines show short paths on a terminal.** `Using ... toolchain:`, `Built`, `Fresh`,
  `Checked`, `Wrote`, `Running`, the `Compiling` progress line and the project compiler's
  promotion messages show a path relative to the current directory when it is inside it, `~/...`
  when it is elsewhere under the home directory, and in full otherwise. Piped output is unchanged.

- **Named arguments use `=`.** Write `size = 14` at the call site. Parameter type annotations
  and struct fields retain `:`.

- **Compiler-reserved language items use `@lang("id")`.** The standard library uses the
  built-in tag syntax for declarations that implement features such as `==` and `??`.

### Fixed

- **Language server: rename and references reach every program.** A declaration in a file that several
  programs import was renamed in one of them only, leaving the others broken. Rename is now refused when
  one of those programs cannot be checked, or has a syntax error or an unreadable import where a use of
  the name could be.

- **Language server: the import quick fix sorts.** It adds the `import` where completion does, among the
  imports in sorted order, not after the last one. Neither puts one above a `module` header any more, which
  was `P3021`, or joins it to a last line that has no line break.

- **Language server: signature help marks the right text.** A parameter's place in the signature was sent in
  bytes to a client that counts UTF-16 code units, so any non-ASCII character before it moved the mark.

- **Language server: the first completion in a file knows its names.** Asked before the file had been
  checked, a file the manifest's program does not read was offered keywords only.

- **Language server: it stays responsive.** Completion no longer blocks hover and the other requests, and
  can be cancelled. Diagnostics keep arriving while you type without pause. Saving an unchanged file starts
  no check. Other open files get their inlay hints and colours refreshed. File watching is registered only
  with a client that supports it.

- **Language server: every request is answered.** A request could wait for ever after an edit to
  `build.ums` alone, or when the compiler could not be started or hung; a compiler that crashed on a
  program's first check also left the server spinning at 100% CPU. A check now has 60 seconds.

- **Language server: one program no longer clears another's errors** in a file they share.

- **Language server: a manifest with an error no longer floods a project with false ones.** Its targets
  are used even when it does not validate (a missing response file, say); when none can be read, the
  manifest's error is shown and files get only syntax errors.

- **Language server: completion emptied lines of its copy of the document** for errors in other files,
  and a killed server left its scratch directory behind; a later server now removes it.

- **A task could free its own result.** Where a `spawn`ed function answered one of its arguments, or a value
  holding one, the argument was released after the `join` while the result still pointed at it. Such arguments
  are no longer released. This leaks where it released before for some tasks that take a struct or a
  container and return one (KNOWN_ISSUES).

- **Two task shapes release what the task was given:** `join f(x)` written as a statement's whole expression,
  and a `spawn` inside an `if` in a `scope`.

- **Editor features lost variants written without commas.** In an enum with payloads, a variant
  on a new line with no comma before it did not resolve.
- **Giving away what a call or `expect` hands back moves the original.** `gone(id(s))`, where `id`
  returns its argument, or `let a = expect(got)` then `drop(a)`, left `s` and `got` readable after
  they were freed. A later use is now `use of moved value`, as after `gone(s)`, whether or not `gone`
  frees what it takes: `(id(s), 1)` moves `s` too. It holds for a `sink` parameter, `drop`, `spawn` and a
  channel's `send`. A borrowed or global value, or an element or field, that a call hands back cannot
  be given away: pass a copy such as `.clone()`.
- **A field or element given to a function that frees it is refused.** `gone(c.name)` and `gone(v[0])`
  freed it under its holder. A function that only reads or stores it still takes it, as `(c.name, 1)`
  does.
- **A `String` released twice.** `let a = s` then `drop(a)`, and a function that returns its own `sink`
  parameter (`let r = pass(s)`), released it again where `s` went out of scope. So did a struct, when
  the result was bound in an inner block.
- **A `String` field or element in a tuple was released twice.** `(c.name, 1)`, and any function that
  stores what its `sink` parameter was given, now copies the text, as a struct literal does.
- A function that sent its `sink` parameter on a `Channel`, directly or through another function,
  had it freed by its caller as well, so `receive` read freed memory.
- `join f(x)` of an `async fn` with a parameter failed to link. A `String` or `Vec` passed this
  way is not freed yet.
- **A task can return and take `Float?` and `I64?`.** The program read released memory: a crash on a
  native build, a wrong answer on WebAssembly.
- **32-bit targets:** short strings lost bytes 4 to 7, and a task or future cut a 64-bit value to
  32 bits.
- **`join f()` could fail to link** when `f` returned a `String` and was spawned nowhere else.
- **A `std/` checkout no longer shows errors in the editor** for builtins, `@lang` tags and
  `std.internal`: `check --std-source` reads the folder as the standard library.
- **The LLVM backend no longer fails or drops debug information at a fixed size** in very large
  programs; its struct, function-address and debug tables now grow.

- **Reassigning a local after handing it to `spawn`** released the old value while the task was still
  reading it: a crash for a `Vec` or a struct, a wrong answer for a `String`. The old value is now kept.
- **A pointer into a local read after the local was assigned again** read freed memory: the store
  released the value the pointer was into. The old value is now kept.
- **Functions that take an address, pass one value `inout` and again, or use `DataView` rows** follow
  the PIR release plan, so they release what they used to leak.
- **Every function follows the release plan**, `spawn`, `join`, `scope { }` and `async fn` included.
  What a task was given is released where the task is known to be joined first: `join` of a local task
  on every path, including in an `if` or `match` header, or a `spawn` directly in a `scope { }` with no
  `return` or `break`, on values declared outside it.
- **A `join` on the right of `and`, `or` or `??` no longer counts as joining.** It may not run, and the
  value the task was reading was freed.

- A program's own `extern fn` is no longer silently replaced by a std function of the same name and
  parameter types: the declaration wins, and the std function is reached through its module
  (`std.fs.rename`).

- **A borrowed value stored after a function handed it back is refused.** `Out { edges: same(e) }`,
  where `same` returns its argument, gave one allocation two owners and read it after it was freed.
  `P4134` and `P4140` now follow a value through named functions, to any depth, `??`, fields, elements
  and `match` payloads. Take the parameter as `sink` or store a copy. Calls through a function value or
  a trait object are not followed yet. The generated code of accepted programs is unchanged (713
  programs compared); checking the compiler's own source takes about 4% more CPU time.
- **String size arithmetic no longer overflows into out-of-bounds memory access.** `Int` sums and
  products of lengths wrapped. `repeat` under-allocated and wrote past the block (`"abc".repeat(1431655766)`
  segfaulted), `substring`, `removeRange` and `scalarSubstring` returned lengths past the end of the
  source for a large count, and `matchesAt` and `indexOf(needle, from)` passed their bounds test for a
  large position. Ranges now clamp. A result longer than 2147483647 bytes panics with `String length
  exceeds 2147483647 bytes`: `repeat`, the padding functions, `concat`, `join`, `replace`, `insert`,
  `StringBuilder`, case conversion, normalization and terminal styling.
- **`--debug` builds that use `std.bigint` link again.** The precompiled library called
  `__aif_release_BigInt`, which a `--debug` build never defined. Such builds now define a release
  helper for every struct.

- **Checking a submodule directly under `src/` resolves imports from the project's `src/` root.**
  `resolveImportPath` in `src/driver/imports.psm` now falls back to walking up to the nearest
  `build.ums` and checking `<manifestDir>/src/` when a direct import misses, so `prismio check
  src/core/cli.psm` no longer reports a bogus `src/core/core/i18n.psm` error.
- **Binding a `Void` expression (`let _ = eprint(...)`) no longer crashes with `SIGTRAP`.**
  `generateVariableDecl` in `src/ir/stmt.psm` now evaluates `Void` initializers for side effects
  without emitting `alloca void` or `store void`.
- **Borrowed `String` parameters stored into struct fields stay valid after the caller returns.**
  Field assignment in `src/ir/stmt.psm` now calls `irDetachedString` instead of `irKeptString`,
  detaching borrowed strings (including parameters stored into `inout` struct fields) while
  remaining a zero-cost no-op for owned values and literals.
- **Executable targets in `build.ums` allow any valid single filename.** `umsValidExecutableName`
  in `ums/model/validation.psm` allows names such as `[` and `c++`, rejecting only empty names,
  `.`, `..`, path separators, and NUL bytes.
- **Invalid Mach-O section specifiers produce a diagnostic.** Function and global declarations are
  checked against the selected target before LLVM emission, avoiding an LLVM abort.

- **Named arguments no longer get redundant parameter hints.** The language server omits a
  parameter name when the argument already writes it, while retaining hints for positional arguments.

- **Checking standard-library source avoids duplicate definitions.** A verified source copy and its
  installed module are recognized as the same entry when resolving transitive imports.

- **Standard-library and language-marker diagnostics have distinct codes.** Each import, manifest,
  index, and reserved marker error now has its own diagnostic code.

- **Target and build-mode errors have distinct diagnostic codes.** `prismio check` reports `P1161` for a
  missing target and `P1162` for an invalid target; a function unavailable in the selected build mode reports
  `P4143`. This restores the diagnostic registry's one-code-per-reporting-site lint check.
- **Trait implementation diagnostics use the public `Vec` spelling.** Orphan, conformance, method signature,
  and duplicate or overlapping implementation messages no longer expose the internal `List` name for vectors.
- **Nested calls no longer drop a temporary twice after passing it to a `sink` parameter.**
  The compiler preserves the ownership transfer when the callee returns the value.
- **Deeply nested regions grow the runtime stack.** Recursive layout no longer aborts
  at 64 live regions.
- **Function values work across package boundaries.** Callback-using `.plib` components
  compile from their archived source with the consumer so both use the same function-value
  layouts and dispatch tables.
- **Prebuilt libraries no longer trigger `P1142` in consumers.** PIR still uses their function bodies
  for ownership analysis and checks move emission only for bodies compiled in the current build.
- **Duplicate struct and enum names are now diagnosed.** `P1150` points to the later declaration and notes the first,
  including when declarations come from different imported files. Function overloads remain supported.
- **Formatter migration was missing from the help.** `prismio --help-all` now lists `fmt --fix` for manifests and
  explains that `--write` saves the migrated output.
- **`prismio --version` said `stdlib (none found)` with the library installed.** It probed for `string.psm` at the
  top of the library, and `std.string` became a folder in 0.3. It prints `libraryRoot()` now, the directory `std` is
  resolved from.
