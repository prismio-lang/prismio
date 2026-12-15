# Changelog

This file records what is changing in **0.4.0**, the release being prepared. It does not carry earlier
releases: those are on the [release notes page](https://docs.prismio.org/releases). The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project follows
[Semantic Versioning](https://semver.org/) (pre-1.0, so a minor release may still break things).

## [0.4.0] - Unreleased

### Added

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

### Fixed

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
- **`prismio --version` said `stdlib (none found)` with the library installed.** It probed for `string.psm` at the
  top of the library, and `std.string` became a folder in 0.3. It prints `libraryRoot()` now, the directory `std` is
  resolved from.
