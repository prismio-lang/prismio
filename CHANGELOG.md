# Changelog

This file records what is changing in **0.4.0**, the release being prepared. It does not carry earlier
releases: those are on the [release notes page](https://docs.prismio.org/releases). The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project follows
[Semantic Versioning](https://semver.org/) (pre-1.0, so a minor release may still break things).

## [0.4.0] - Unreleased

### Added

- **PIR P6 ownership passes (`settle`, storage agreement, `pir.parts`, `delegate`).** Pass-through
  calls release losing unique-heap struct arguments behind a pointer-equality guard (`PirOp.SETTLE`,
  taking `test_269_struct_pass_through_escapes` from 9 to 7 leaked blocks). Mixed frame/heap bindings
  agree on heap storage (`irRaisedFrameSites`). Signature-driven `pir.parts` replaces the AST walk
  with a conservative fallback to `chainLetsPartLeave`. Field ownership delegation (`PirOp.DELEGATE`,
  `src/pir/delegate.psm`) releases delegated struct fields through generated typed release hooks.
- **Opt-in PIR-to-AIF constraint emitter (P7, `PRISMIO_PIR_AIF=1`).** `src/aif/pir_emit.psm` emits
  AIF constraints directly from PIR for every covered function (keeping one location per global and
  falling back to `aifBuildFunction` for refused functions). Reaches exact leak-ledger parity with
  the AST walk across 957 programs (`9,018` leaked in 55 programs, 0 violations, and 4 strict
  allocation wins removing 68 allocations), 42/48 agreement on `tools/aif_differential.py` (all 23
  non-`main.psm` files match 100% of tier, site, and thread counts), 62/62 clean under
  `tools/sanitizer_smoke.py`, 416/417 on `tools/pir_differential.py` (`test_287` known), and
  byte-identical two-generation LLVM IR fixpoints on `src/main.psm`. Adds `run_pir_p6_test` and
  `run_pir_p7_test` in `tests/harness/pir.py`.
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
  The internal UMS target is named `stdlib`, and existing `std.*` imports are preserved.
  From the checkout root, `prismio stdlib` refreshes the release toolchain and
  `prismio stdlib-check` validates and shows the exports.
- **Standard-library intrinsic access follows verified source.** A module name supplied with
  `--module` cannot grant access to the compiler's internal builtins.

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

- **Named arguments use `=`.** Write `size = 14` at the call site. Parameter type annotations
  and struct fields retain `:`.

- **Compiler-reserved language items use `@lang("id")`.** The standard library uses the
  built-in tag syntax for declarations that implement features such as `==` and `??`.

### Fixed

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
