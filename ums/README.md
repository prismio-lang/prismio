# Unified Manifest System (UMS)

UMS is Prismio's project manifest and build-orchestration subsystem. It is
self-hosted Prismio code and deliberately lives at the repository root, beside
the compiler rather than inside `src/`.

The initial implementation provides:

- upward `build.ums` discovery;
- a dedicated lexer and recoverable parser;
- a generic DSL AST followed by semantic lowering;
- separate project metadata and build configuration models;
- executable, library, and test target models;
- implementation, API, and test dependency models;
- validation with stable `UMSxxxx` diagnostic codes;
- local-path dependency resolution and a versioned lockfile;
- token-preserving dependency edits for existing manifests;
- build plans rooted at `.prismio/build/<profile>/`;
- project-mode integration for `init`, `build`, `run`, `test`, and `clean`; and
- project-defined commands composed of build, run, and shell steps;
- `const` and `enum` declarations with `${NAME}` interpolation, resolved before lowering; and
- `import build`, the manifest's `project` values as a module the compiler writes in memory.

## Manifest syntax

```ums
project {
    name = "http"
    version = "1.0.0"
    prismio = "1.0"
    description = "HTTP client library"
    license = "MIT"
    authors = [
        "Saksham Jaiswal"
    ]
}

targets {
    executable("http") {
        entry = "src/main.psm"
    }
}

dependencies {
    implementation("json", "1.2.0")
}

commands {
    command("dist") {
        description = "Package a release archive"
        build("http")
        run("tools/package.py", "--out", "dist", args)
    }
}
```

Statements do not require semicolons, although semicolons are accepted. UMS
accepts `//` and `#` line comments. Strings support `\\`, `\"`, `\n`, `\r`, and
`\t` escapes. Assignments may also use flat arrays of scalar values; a trailing
comma is accepted.

Supported top-level blocks and declarations are:

- `toolchain { host = ".prismio/build/debug/compiler" }` (optional; when
  present it must be the first block so an older global compiler can read this
  stable prefix without parsing the remaining manifest). The path is relative
  to the manifest, or absolute, and may name another project's host -- a
  sub-project can use `../.prismio/build/debug/prismio`. Only a host under the
  project's own `.prismio/` is removed by `clean`. Write it without an extension: on
  Windows the host, like every executable and test target, is built as
  `<name>.exe`, and the path is resolved to match
- `project { name = "..."; version = "..."; prismio = "..." }`
- optional project metadata: `description = "..."`, `license = "MIT"`, and
  `authors = ["Name", "Another Name"]`
- `licenseFile = "LICENSE"` as a project-relative alternative to `license`;
  the two fields are mutually exclusive
- `targets { executable("name") { entry = "..." } }`
- `targets { library("name") { entry = "..." } }` (one package library with
  the same bare name as `project.name`, in addition to executable and test targets)
- `targets { test("name") { entry = "..." } }`
- in a target, `runtime = "installed"` (the default: the Prismio runtime the
  toolchain ships is merged into the program) or `runtime = "none"` (the
  target's native sources provide every runtime symbol themselves)
- in a target, `exportDynamic = true` (the executable's symbols are visible to
  code it loads at run time, such as a JIT-compiled module)
- `native { source("c/codec.c", "c/util.c") }` (C files compiled with the
  toolchain's clang at `-O2`, `-g` in a profile with debug info, and linked in
  declaration order)
- `native { include("c/include") }`, `native { define("NAME=1") }`,
  `native { flag("-Wall") }` and `native { responseFile("flags.rsp") }` (the
  flags every native source compiles with)
- `link { library("sqlite3") }` (passes `-lsqlite3`)
- `link { search("native/lib") }` (a project-root-relative native search path)
- `link { file("native/libcodec.a") }` (an exact project-root-relative object or library)
- `link { framework("Security") }` (Mach-O targets only)
- `link { responseFile("link.rsp") }` (linker arguments from a file another
  tool wrote, as `pkg-config` or `tools/setup_llvm.py` would)
- in a target, `after { run(...) shell(...) }` (steps run once the target is
  built; see [After steps](#after-steps))
- `profiles { debug { debugInfo = false } release { overflowChecks = true } }`
  (the `debug` profile builds with `-g` and overflow checks, `release` with
  neither; a block changes that for its profile; `strictFloat = true` keeps float
  adds in source order, as `--strict-float` does)
- `dependencies { name = path("../local-project") }`
- `dependencies { name = path("../artifacts/name.plib") }`
- Existing local `implementation`, `api`, and `testImplementation` calls with
  a third path argument still work. `testImplementation` applies to tests.
- `commands { command("name") { ... } }`

## The standard library

`stdlib = false` on a target builds it with no standard library: `import std.*` is refused
(P1172), and the target's own files may declare the `@lang` items the language asks for.

A library named `std` with `stdlib = false` is the standard library itself. Its `std.*` imports
read this folder, and `prismio build` checks every module and writes nothing; the toolchain's
build packages it.

## Compiler builtins

`builtins = true` on a target lets the package's files call the compiler's
`__builtin_*` functions. Each file that does asks for them:

```ums
targets {
    library("lowlevel") {
        entry = "lowlevel.psm"
        builtins = true
    }
}
```

```psm
import __builtin

public fn byteCount(s: String) -> Int { return __builtin_string_len(s) }
```

The permission is the package's: one target with the setting is enough, and it is
read from the nearest `build.ums` at or above the importing file. Builtins have no
compatibility promise. Programs should use `std.*`.

## Local package libraries

A library target's entry exposes its `public` declarations under `import name`.
Source imports bring its helper modules along. An executable or test from the
same project can import the library directly. Running `prismio build name`
produces a portable `.plib` in the selected profile's build directory, normally
`.prismio/build/debug/name.plib`.

Use `exports` to expose additional modules from the same library:

```ums
targets {
    library("xefy") {
        entry = "framework/xefy.psm"
        exports = ["xefy.ui", "xefy.theme", "xefy.gfx"]
    }
}
```

Each entry is a dotted source path relative to the entry module's directory.
Here `xefy.ui` can name `framework/xefy/ui.psm` or the folder `framework/xefy/ui/`.
If both exist, `"xefy.ui"` exports the file and `"xefy.ui.*"` exports the folder.
An entry such as `ui` instead looks for `framework/ui.psm` or `framework/ui/`,
under the same public name `xefy.ui`.

A folder export exposes its modules and nested folders, excluding any path
with an underscore-prefixed segment. `import xefy.ui` loads the file if exported,
or the folder's immediate modules. `import xefy.ui.*` reads the immediate modules
explicitly. Consumers can select a public declaration with `import xefy.ui.Button`
or import a nested module by its full path. Unlisted modules stay private.

A consumer can give `path(...)` the library's project directory or a portable
package `.plib`, relative to the consumer's `build.ums`. Use the package name as
the dependency key. The consumer's `lib/` holds one artifact per direct dependency.
A unique transitive dependency travels in its owning artifact. A transitive
dependency shared by several artifacts is placed in `lib/shared/` unless one of
the direct artifacts already supplies it. The compiler merges each component once.
The v2 `prismio.lock` records the local graph, versions, paths, and input hashes.
Registry resolution is planned for 0.5.0 and reports `UMS2211` today.

Package `.plib` files must match the consumer's compiler, target, runtime,
and profile semantics. The package targets in this release carry Prismio code.
Native source inputs and C-facing library outputs belong to the interop plan.

`prismio run --verify name` or `prismio test --verify` selects the verification
sections and enables the runtime's allocation ledger.

## After steps

A target's `after` block runs its steps once the target has been built, in
order, and a step that fails fails the build:

```ums
executable("app") {
    entry = "src/main.psm"
    after {
        run("sign", output)
        shell("cp", "assets/icon.png", ".prismio/build")
    }
}
```

The steps are `run` and `shell`, as in a command (below), with one bare word of
their own: `output`, the file just built. A `run` step may name an executable
target with no `after` steps of its own, which is built first, or a `.py` or
`.psm` file. A `build` step is a command's business and is refused (`UMS2117`).
While a project compiler replaces itself, `output` is the staged candidate, so
what the steps build comes from the compiler about to be promoted.

Nothing about a target is built into the toolchain. The Prismio compiler is an
ordinary executable in this repository's `build.ums`: its C runtime and backend
are its `native` sources, it declares `runtime = "none"` because it carries the
checkout's runtime, and it links LLVM through the response files
`tools/setup_llvm.py` writes. The rest of its toolchain -- the runtime bitcode
and the standard library precompiled -- is built by its `after` step, which runs
this repository's `tools/toolchain_layout.psm`.

`license` accepts a non-empty SPDX-shaped expression. The manifest validator
checks its structure; a future package registry owns validation against its
versioned SPDX identifier catalogue. Authors and descriptions must not be empty.
`prismio init` keeps its generated manifest minimal and does not write empty
metadata placeholders.

## Project commands

A `commands` block declares commands the project owns. Each is a name, an
optional `description`, and one or more steps run in declaration order; the
command stops at the first step that fails.

```ums
commands {
    command("dist") {
        description = "Package a release archive"
        build("http")
        run("tools/package.py", "--out", "dist", args)
    }
}
```

Two step forms.

**`build("target")`** builds a declared target, and takes nothing else.

**`run(subject, "arg", ...)`** runs one thing, and works out how from the
subject:

| Subject | What happens |
|---|---|
| a declared target | it is built, then executed |
| a `.py` file | run under this host's Python (`py -3` on Windows when the launcher is installed, else `python`; `python3` elsewhere) |
| a `.psm` file | compiled into the profile's `tools/` directory, then executed |

Anything else is a manifest error rather than a guess, because the toolchain has
to know how to start what it is given. A `.psm` tool is not a declared target and
deliberately does not become one: a target is something the project builds every
time, a tool is something it runs when asked.

**`shell("program", "arg", ...)`** starts any program, and you own its
portability. A program written with a path separator resolves against the project
root; a bare name is looked up on `PATH`. Reach for it when `run` cannot help --
`git`, `clang`, a platform-specific script. Despite the name, no shell is
involved: a shell builtin needs the shell named, `shell("cmd", "/c", "dir")` or
`shell("sh", "-c", "...")`, and a `.sh` script needs `sh` on Windows.

No step goes through a shell. Each argument is one element of the program's
argument vector, so `$(...)`, backticks, quotes and a trailing backslash reach
it exactly as written. Every step starts in the project root, whatever directory
the command was run from, because the manifest's relative paths were written
relative to it. A step that fails ends the command with that step's exit
status. The bare word `args` splices in whatever the user typed after the
command name, keeping its position among the fixed arguments; it is the only
identifier a step argument accepts.

`--release` among those arguments selects the profile the command's build steps
use, and is still forwarded, so one flag reaches both halves of
`prismio dist --release`.

A `build` step may not name the `toolchain.host` target. Rebuilding the host
stages a candidate the global parent promotes only after the process exits, so
every later step in the command would still run the previous compiler while
reading as though it ran the new one. `prismio build` is how the host is
rebuilt.

Built-in commands win. A manifest that names one of `init`, `build`, `run`,
`test`, `clean`, `check`, `bootstrap`, `aif`, `dump-ast` or `runtime-hash`, or a
name ending `.psm`, is rejected when it loads (`P1062`), rather than silently
declaring a command that could never be dispatched. Which names are reserved is
CLI policy and lives in `src/project/commands.psm`; UMS validates a command's
shape and does not know the verb list. A command name starts with a letter or a
digit, so a flag can never be one.

## Manifest edits

`umsManifestAddDependency` edits source text instead of serializing a project
model. Existing comments, whitespace, newline style, quoting, and declaration
order remain byte-for-byte unchanged; the writer inserts only one declaration,
or appends a `dependencies` block when none exists. It refuses malformed
manifests and duplicate declarations without changing the returned source.

The writer returns text plus a `changed` flag. It deliberately does not open or
overwrite `build.ums`; a future dependency CLI can validate the edit before it
chooses when and how to replace the file.

## CLI behavior

From a project directory or any descendant, UMS backs these commands:

```text
prismio init [name]
prismio build [--release] [target...]
prismio run [--release] [target] [-- program-args...]
prismio test [--release] [test...]
prismio clean [--release]
prismio <command> [args...]
```

`run` exits with the program's own status. A word that does not end in `.psm`
names a target, so `prismio build server` builds the target called `server`.

UMS finds the nearest ancestor `build.ums`, validates it, creates a build plan,
and hands each planned entry/output pair to the existing compiler pipeline.
Artifacts are written below `.prismio/build/<profile>/`. The legacy
explicit-source form remains available:

```text
prismio build src/main.psm -o app
```

`toolchain.host` creates a two-layer command boundary. Global `prismio` reads
only that stable first block. It runs the host only if this machine promoted it:
promotion writes `<host>.trusted` with the file's identity (device, inode, size,
modification time), and a host that does not match -- one a cloned repository
brought with it, or one edited after promotion -- is never started, for any
command (`P1077`). If the host is absent, untrusted or cannot start, global
Prismio processes the command itself; otherwise it forwards the original
argument vector and working directory, and the host parses the full manifest. A
hosted failure is returned directly, with the host's exit status, and is never
replayed globally.

When the executable whose planned output equals `toolchain.host` rebuilds the
running host, it writes a checked `.next` sibling. The global parent promotes
that candidate only after the hosted process exits, which works on Windows and
preserves the last known-good compiler. Host identity comes from the configured
path, not from a special target kind or anything built into the toolchain.
`clean` follows the same ownership rule: the host plans the clean, then its
global parent removes the running host after it exits.

See [ARCHITECTURE.md](ARCHITECTURE.md) for subsystem boundaries and extension
points.
