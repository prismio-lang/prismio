# UMS plan: profiles, typed values, formatter, grammar, and local libraries

The manifest language itself, in three parts by release:

| Part | Release | What |
|---|---|---|
| 1 | **v0.3.0** (kept in 0.3.0 by the maintainer, 2026-12-02) | Profiles and `optimization`, built-in enums, the `build.ums` formatter |
| 2 | v0.4.0 | Calls as values and named arguments, `Budget(...)`, library targets, and local `.plib` dependencies |
| 3 | v0.5.0 | Registry and Git sources, scoped string keys, and `as` (`docs/REGISTRY_PLAN.md`) |

v0.3.0 needs no parser change beyond a trailing comma in argument lists: profiles and enums use bare identifiers,
which the parser already reads. Work without a release is listed in §7.

Decided 2026-11-30 with the maintainer. Where a line says *assumed*, it was not asked and is the
default this plan builds unless someone says otherwise.

## 0. Where UMS stands (read before building)

- The parser's AST is generic: assignments, scalar values (`STRING`, `INTEGER`, `BOOLEAN`,
  `IDENTIFIER`, flat `ARRAY`), calls with **positional scalar** arguments, nested blocks
  (`ums/parser/ast.psm`). A call is a *statement*, never a value.
- `profiles` accepts only `debug` and `release` (`UMS2701`), with `debugInfo`, `overflowChecks`,
  `strictFloat` (`ums/model/lowering.psm:603`).
- The optimization level is never written. `program_opt_level()` (`runtime/build_driver.c:1146`)
  is 3, or 0 when `-g` is on. This repository's `build.ums` sets `debugInfo = false` in `debug`
  only to get an optimised compiler.
- The backend already has all six levels: `ir_set_opt_level` takes 0–3, `IR_OPT_SIZE` (4) and
  `IR_OPT_MIN_SIZE` (5); LLVM 23 has no Os/Oz pipeline, so 4 and 5 run O2 over functions marked
  `optsize`/`minsize` (`runtime/llvm-api-backend.c:7957`). Policies are wiring, not new codegen.
- `runtime = "none" | "installed"` is a string checked against two words (`lowering.psm:306`).
- `prismio fmt` formats `.psm` only (`src/fmt/command.psm`). Nothing formats `build.ums`, which is
  why this repository's `authors = [` and `source(` arguments sit at the wrong indent.
- **Hazard:** the compiler parses `build.ums` itself (the seed is not involved), but this
  repository's own `build.ums` may use a new key only after a host that understands it is built
  and promoted (`prismio build`, then `prismio bootstrap --promote` if the old host cannot).

---

# Part 1 — v0.3.0

**Built 2026-12-02** (steps 1-4 and the editor/docs work of 6). Step 5 done: this repository's `build.ums` is on the new forms, after a seed that parses them was cut from the 0.3.0 compiler (the old seed cannot read a trailing comma in an argument list or `optimization`, so a manifest cannot use a feature before the seed that knows it is committed).

## 1. Profiles

### 1.1 Shape

```ums
build {
    defaultProfile = debug
}

profiles {
    debug {
        optimization = none
        debugInfo = true
        overflowChecks = true
    }

    release {
        optimization = performance
        debugInfo = false
        overflowChecks = false
    }

    releaseSize {
        inherits = release
        optimization = size
    }
}
```

- **Profile names are user-defined.** A name is an identifier: `[a-z][A-Za-z0-9]*`, at most 32
  characters. `debug` and `release` always exist with the defaults in §1.3, so a manifest with no
  `profiles` block builds as today.
- **`defaultProfile`** (a profile's name, bare; a string is `UMS2715`) is the profile `prismio build`
  uses with no flag. Default `"debug"`. It must name a declared or built-in profile (`UMS2710`).
  This repository names `release`: its output is the project host every command here runs.
- **`inherits = <profile>`** copies every setting of that profile, then applies this block's.
  One level or a chain; a cycle is `UMS2711`, an unknown name `UMS2712`. A profile without
  `inherits` starts from the `debug` defaults if its name is `debug`, from `release` if it is
  `release`, and **must** say `inherits` otherwise (`UMS2713`): a custom profile that silently
  started from one of them is the bug inheritance exists to stop.
- **Selecting one:** `--profile <name>` on `build`, `run`, `test`, `clean`. `--release` stays as
  `--profile release`. Giving both is `P10xx` (new code, the CLI owns it).
- **Output** is `.prismio/build/<profile>/` as today, so profiles never share objects.

### 1.2 `optimization`: the `OptimizationPolicy` built-in

| Value | Level | Meaning |
|---|---|---|
| `none` | -O1 | No optional optimization beyond the cheap, debugger-friendly ones |
| `size` | -Os (level 4) | Smaller code where it costs little speed |
| `minSize` | -Oz (level 5) | Smallest code, speed second |
| `balanced` | -O2 | Balanced |
| `performance` | -O3 | Runtime speed first (today's release) |

- *Decided:* `none` is -O1, and a manifest cannot ask for -O0: there is no backend-level
  override (decided: the five policies cover every case). The single-file
  `prismio build file.psm -O0` flag is unchanged; it is not a manifest setting.
- **`debugInfo` no longer decides the level.** Today `-g` forces -O0; after this, `debugInfo`
  only emits DWARF, and `optimization` alone picks the level. `debug` with `optimization = none`
  and `debugInfo = true` builds `-O1 -g`.
- **Moves output:** `debug` builds go from -O0 to -O1. That changes the object code of every debug
  build, but not the IR a fixpoint compares (`gen build -o x.ll` is unaffected), so the
  byte-identical rule is not broken. Check the debugger walkthrough in the docs still holds at -O1
  (`apps/docs` debugging page); if a fixture asserts -O0 behaviour, it names it.
- This repository's `debug` profile becomes `optimization = performance`, `debugInfo = false` with
  its comment rewritten, because "drop `-g` to get -O3" stops being how it works.

### 1.3 Built-in defaults

| Setting | `debug` | `release` |
|---|---|---|
| `optimization` | `none` | `performance` |
| `debugInfo` | `true` | `false` |
| `overflowChecks` | `true` | `false` |
| `strictFloat` | `false` | `false` |

### 1.4 Validation codes (new)

Codes in use run to `UMS2704` in this range (checked 2026-11-30); the new ones start at `UMS2710`.

`UMS2701` changes meaning (any valid name is accepted); `UMS2710`–`UMS2713` as above; `UMS2714`
unknown profile setting (lists the known ones); `UMS2715` a setting of the wrong type, naming the
type (`optimization takes an OptimizationPolicy: none, size, minSize, balanced, performance`).

## 2. Typed values and built-in enums

### 2.1 Built-in value types

UMS owns a small set of enums. A user never declares them and writes the variant bare.

| Type | Variants | Used by | Release |
|---|---|---|---|
| `OptimizationPolicy` | `none`, `size`, `minSize`, `balanced`, `performance` | `profiles.*.optimization` | 0.3.0 |
| `RuntimeMode` | `installed`, `none` | `executable/test.runtime` | 0.3.0 |
| `CodeModel` | `small`, `kernel`, `medium`, `large` | `codeModel` | 0.3.0 |
| `SizeUnit` | `B`, `KB`, `MB`, `GB`, `KiB`, `MiB`, `GiB` | `Budget(...)` | 0.4.0 (BUDGET_PLAN) |
| `BudgetMode` | `strict`, `auto` | `Budget(...)` | 0.4.0 (BUDGET_PLAN) |

Strings stay strings where the value is open-ended: `triple`, `features`, paths, versions,
license, names.

### 2.2 How a bare word resolves

1. **By the property it is assigned to, or the argument position it fills.** `optimization`
   expects `OptimizationPolicy`, so `none` there is `OptimizationPolicy.none`; `runtime` expects
   `RuntimeMode`, so the same word is `RuntimeMode.none`. The word `none` belonging to two types
   is fine because the slot always says which. (Argument positions arrive with Part 2.)
2. **Qualified always works:** `OptimizationPolicy.performance`, `RuntimeMode.none`.
3. **A user `const` or `enum` may not take a built-in's name** (`OptimizationPolicy`, …) or a
   built-in variant's name at the top level (`const none = …` is `UMS2608`, next in the
   constants range). Without this rule a `const performance = "fast"` would silently change what
   `optimization = performance` means. Names reserved for 0.4.0's types are reserved from 0.3.0,
   so no manifest written against 0.3.0 breaks when they arrive.
4. A bare word in a slot that takes no enum (or the wrong one) is `UMS2715` with the expected type
   and its variants.

Naming: built-in variants are lowerCamel (`minSize`) like `true`/`false`, except units, which keep
their SI spelling (`MiB`). User enums keep their own style (`Channel.BETA` in the constants docs).

### 2.3 Migration from strings

`runtime = "none"` and `codeModel = "kernel"` keep working through 0.3.x with warning `UMS2730`
("write `runtime = none`"), and become errors in 0.4.0. `prismio fmt --fix` (§3.4) rewrites them.
This repository's `build.ums` moves to the bare form once the host is promoted.

## 3. Formatter for `build.ums`

### 3.1 Surface

- `prismio fmt build.ums`, `prismio fmt <dir>` (now also picks up every `build.ums` in it),
  `--check`, `--write`, `--stdin --ums` (the editors send a buffer with no path), `--range`.
- One formatter, in `ums/format/format.psm`, called by `src/fmt/command.psm` for `.ums` and by the
  language server's formatting request for `.ums` documents. The VS Code and JetBrains plugins get
  it through LSP; neither formats on its own.

### 3.2 Rules

- 4-space indentation per block level; no tabs; LF; one trailing newline; no trailing spaces.
- One blank line between top-level blocks; at most one blank line anywhere; none after `{` or
  before `}`.
- `key = value` with one space each side of `=`.
- **Arrays and argument lists:** stay on one line if the whole statement fits in 100 columns and
  has no comment inside; otherwise one item per line at one indent deeper, closing bracket on its
  own line at the statement's indent, with a trailing comma. `authors` differs: two or more are
  always one per line, a single one keeps the shape it was written in, and neither has a trailing
  comma:

  ```ums
  authors = [
      "Saksham Jaiswal",
      "Ada Lovelace"
  ]

  source(
      "runtime/lang_runtime.c",
      "runtime/program_support.c",
  )
  ```

  This is exactly today's bug: the items were left at the statement's indent. **The parser must
  accept a trailing comma** in argument lists, as it already does in arrays
  (`ums/parser/parser.psm:119`; `parseArguments` does not); that is the one grammar change 0.3.0
  needs.
- Arguments are kept in the order written (the formatter never reorders).
- **Comments are kept** where written: a line comment stays on its line, a comment above a
  statement stays above it and takes its indent. Nothing is ever deleted.
- Strings and numbers are printed as written (no quote or escape normalisation), so the formatter
  cannot change a value.
- When Parts 2 and 3 add value calls, named arguments, string keys and `as`, the same rules apply
  to them: a value call lays out like a statement call, `name = value` arguments follow the
  positional ones as written.

### 3.3 Guarantees and tests

- **Idempotent:** formatting formatted output changes nothing. A test formats every fixture in
  `ums/tests/`, this repository's `build.ums` and `sandbox/build.ums` twice and compares.
- **Meaning-preserving:** lower the document before and after; the two `UmsProjectModel`s must be
  equal. Run on every fixture.
- **Refuses a file that does not parse** (prints the parse error, writes nothing), as `.psm` does.
- Token-based like `manifest_writer.psm`: it reprints from the lexer's tokens plus comments, not
  from the AST, so a construct lowering does not know survives.

### 3.4 `--fix`

`prismio fmt --fix build.ums` also applies migrations. In 0.3.0: string → bare enum (§2.3). In
0.5.0: the old dependency calls → the new blocks (REGISTRY_PLAN §2.6). Without `--fix` the
formatter only lays out.

## 4. v0.3.0 order of work

1. Trailing comma in argument lists, with a fixture.
2. Built-in enums and contextual resolution (§2), the reserved names, `runtime`/`codeModel`
   migration warnings.
3. Profiles (§1): user names, `inherits`, `defaultProfile`, `--profile`, `optimization`,
   decoupled `-g`.
4. Formatter (§3), then `--fix` for §2.3; LSP formatting for `.ums`.
5. Build, promote the host, then move this repository's `build.ums` to the new forms in one
   commit, formatted.
6. Docs in both apps: the `docs` package-manager page (profiles, the policy table, enums, the
   formatter) and the `developers` UMS architecture page; `ums/ARCHITECTURE.md` "Current
   limitations" updated; the 0.3.0 release notes. Run the doc-example check in each app.

Tests: `prismio suite full` before each commit under `ums/`, `src/`; `prismio verify` before the
profile change lands, since it moves debug builds to -O1.

---

# Part 2 — v0.4.0

## 5. Calls as values and named arguments

Needed by `Budget(64, MB, auto)` (BUDGET_PLAN) and local `path(...)` in 0.4.0. The 0.5.0
registry plan uses the same grammar for `git(...)`.

```ums
binaryBudget = Budget(64, MB, auto)
```

- **Value-position calls.** A value may be `Name(arg, ...)`. Arguments are values (recursively:
  a call may take a call) followed by **named arguments** `name = value`, positional first
  (`UMS1105` otherwise). The AST gains `UmsAstValueKind.CALL` whose payload is an index into a new
  `UmsAstDocument.values` table, keeping the existing index-not-recursion rule (`ast.psm` says why).
- **Bare words in argument positions** resolve by the argument's type (§2.2, rule 1), so
  `Budget(64, MB, auto)` needs no qualification.
- **Statement calls are unchanged** (`source(...)`, `run(...)`, `executable("x") { }`), and gain
  named arguments for free.
- **Error recovery:** an unclosed `(` recovers at the next line that starts a statement, as blocks
  do today. Each new form gets a fixture in `ums/tests/` and a case in `ums/test_ums.psm`.
- The formatter (§3) learns the new form in the same change.

## 5.1 Local libraries and dependencies

UMS already lowers `executable`, `library`, and `test` to distinct target kinds and requires an
`entry` file for each. Validation currently rejects `library` with `UMS2313`. The source CLI's
`--emit plib --module <name>` writes a single module, which is the format used by the installed
stdlib. Local path dependencies are recorded in `prismio.lock` but do not reach source imports
or the merge (`P1081`).

Use `targets.library(...)` to declare the package output. The entry is a library module with a
public API and requires no `main`. Its imports give the compiler the reachable source modules.
An executable has its own entry and may import its project's library by name. A file array
would leave the public root ambiguous and duplicate the module graph. A flag on `executable`
would make one target name select two different output and entry contracts.

```ums
// ../skia/build.ums
project {
    name = "skia"
    version = "1.2.0"
    prismio = "0.4.0"
}

targets {
    library("skia") {
        entry = "src/lib.psm"
    }
    executable("demo") {
        entry = "examples/demo.psm"
    }
}
```

- In 0.4.0 a project can have one package library target, named after `project.name`, and
  any number of named executables and tests under the usual target rules. The package name
  must be a valid bare identifier because it is also the dependency key and import root. `import skia`
  exposes the entry module's public declarations. Reachable helper modules travel with the
  entry and keep their visibility. A library can expose additional modules with
  `exports = ["skia.paint", "skia.path"]`. These dotted source paths are relative to
  the entry's directory and can name files or folders. Exported folders support
  direct module and declaration imports, with nested imports by full path.
  A `.*` suffix exports the folder when a same-named file exists.
  Importing the entry does not re-export its imports. An
  app that needs to name a type declared by a transitive package must declare and import that
  package itself. Multiple separately importable libraries can be separate projects.
- `prismio build skia` emits a portable package `.plib` in the profile's build directory
  (`.prismio/build/<profile>/skia.plib` by default)
  with its non-toolchain dependency closure. Ordinary project builds include library targets.
  An executable or test in the same project can `import skia` without a self-dependency. The
  planner makes the library available before compiling such targets, regardless of declaration
  order. Library targets cannot be run. The existing per-module CLI emitter still serves the
  toolchain. Static and shared native targets are separate output modes in [INTEROP_PLAN.md](INTEROP_PLAN.md).

A consuming project declares either kind of local input in `dependencies`:

```ums
dependencies {
    llvm = path("../llvm")
    skia = path("../skia")
    flutter = path("../artifacts/flutter.plib")
}
```

- `path(...)` is relative to the declaring `build.ums`. A directory needs a manifest and a
  library target. A file needs a compatible package `.plib` with all its non-toolchain
  dependencies embedded. The manifest key must match the package name in either case.
  `lib/` is build output and is not an implicit import search directory.
- A source dependency is built by the consuming toolchain for the consuming target and profile.
  Its executable and test targets, commands, `after` steps, and toolchain settings are not run.
  v0.4.0 packages contain Prismio modules. Native library output and packaging native inputs
  are separate interop work. Diagnose unsupported native package inputs at the target.
- Existing local `implementation(...)`, `api(...)`, and `testImplementation(...)` calls remain
  readable during migration, with their existing scope. New assignments in `dependencies` are
  production dependencies, also available to tests. Scoped string keys, `as` and the new
  dedicated dev/build blocks follow in 0.5.0.

## 5.2 Package artifacts and `lib/shared/`

1. **Resolve.** Load each source manifest or prebuilt package index and intern the graph before
   compilation. Canonical nodes carry package name, exact version, and input identity. An embedded
   package carries its own identity, so the enclosing `.plib` hash does not determine sharing.
   Share only when the component inputs and build compatibility agree. Report cycles and conflicting
   resolutions with the chains that introduced them. v0.4.0 accepts one resolution per package
   name in a graph. Multiple versions of the same package follow in 0.5.0. Reject import roots that
   clash with declared dependencies, project modules, or reserved roots.
2. **Place.** Each direct dependency has `lib/<name>.plib` and also serves any transitive edge to
   the same node. Starting from those artifacts, visit dependents before their dependencies. A
   transitive node reached from one artifact is embedded in that artifact. If reached from several,
   give it `lib/shared/<name>-<version>.plib` and write references to it. Continue with that shared
   artifact as the owner of its own unique dependencies. Placement can change without recompiling
   an otherwise identical component. If LLVM and Skia both use the app's direct Flutter dependency,
   both reference `lib/flutter.plib`. If Flutter is only transitive, both reference
   `lib/shared/flutter-1.2.0.plib`. If only Skia uses it, Flutter is embedded in `lib/skia.plib`.
3. **Compile and package.** Build source components in dependency order. Keep interfaces, generic
   bodies, dependency edges, and target bitcode indexed by component inside each `.plib`, with
   compiler/runtime compatibility and normal/verification sections. Use these records to assemble
   both portable files and the project-local layout. A prebuilt input can be repacked into the
   project's layout without changing the original file. Validate target, compiler/runtime ABI,
   and codegen settings that affect semantics before using prebuilt code. Use stable package/module
   identity across the compiler's import, type, symbol, and artifact lookup. Verify layouts and
   ownership at the separately compiled interface. LLVM optimization runs after the final merge.
4. **Import and merge.** Build, run, test, and editor/semantic checks use the same manifest bindings.
   Each module imports its own declared dependencies. A package embedded in or referenced by a
   dependency does not automatically enter the app's import scope. Read interfaces and instantiate
   generics as needed, then merge each resolved component's bitcode once, with one copy of its
   globals. Resolve runtime and stdlib through the consuming toolchain.
5. **Reuse.** The local part of the v2 lockfile records the dependency graph, relative paths, resolved
   versions, and hashes (consult [REGISTRY_PLAN.md §3.4](REGISTRY_PLAN.md#34-lockfile-v2-prismiolock)
   for the common format). Upgrade v1 locks on resolve. Build freshness keys include source or
   artifact inputs, dependency keys, compiler, target, and profile settings. Keep generated
   outputs separate from user inputs. Publish complete artifacts via staging and serialize updates
   to the project `lib/` view so concurrent builds cannot read mixed generations. `clean` removes
   tracked generated outputs and preserves user-supplied files in `lib/`.

Verify the normal project build with a library project used by a sibling executable, an external
path consumer, and a consumer given only the portable `.plib`. Exercise generic instantiation,
an owned value crossing the library boundary under `--verify`, and a diamond with one shared
global through each of the three placements above. Check rebuilds after an input changes, two
profiles using the same `lib/`, and diagnostics for missing files, cycles, incompatible prebuilt
files and conflicting resolutions. Keep existing stdlib module artifacts working.

---

# Part 3 — v0.5.0

## 6. String keys and `as`

Extend the v0.4.0 dependency assignments with scoped keys and aliases (REGISTRY_PLAN §2).

```ums
dependencies {
    "@flux/parser" = path("../parser")
    "@b/charts" = "1.0.0" as bcharts
}
```

- **String keys.** An assignment's name may be a string literal. Only `dependencies`,
  `devDependencies` and `buildDependencies` accept one (REGISTRY_PLAN §2.1); anywhere else it is
  `UMS2016`.
- **`as <identifier>`** after a dependency value. Only valid there.
- `manifest_writer.psm` learns to write value calls, string keys and `as`, so `prismio add` can
  emit them; the formatter learns them in the same change.

---

## 7. Later (no release yet), in order

1. **Native library output** from `library("x")`: static and shared formats for foreign callers.
   Package `.plib` output is planned in §5.1. See INTEROP_PLAN, step 2.
2. **Platform conditions** for `native` sources and flags:
   `when (os == windows) { source("runtime/win.c") }`, with `os`, `arch`, `triple` as built-ins.
3. **`dependsOn`** between commands, and `env("NAME", "value")` for a step.
4. **Workspaces:** one `build.ums` naming member projects that share a lockfile and output
   directory (`sandbox/` points at its parent's host today to get half of this).
5. **Per-target profile overrides** (`executable("x") { profile release { optimization = size } }`).
6. **LTO, `strip`, `targetCpu`** as profile settings, each a typed value.
7. **Incremental fingerprints** under `.prismio/build/fingerprints/` (the seam in
   `ums/ARCHITECTURE.md`).
8. **Editor completion** of keys and built-in values from one schema table that lowering also
   uses, so the two never disagree.
