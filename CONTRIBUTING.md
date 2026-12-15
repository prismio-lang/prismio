# Contributing to Prismio

Thanks for looking at Prismio. This page covers building the compiler, running the tests, and what a change needs before it is reviewed.

- [Overview](#overview)
- [What to work on](#what-to-work-on)
- [Prerequisites](#prerequisites)
- [Getting started](#getting-started)
- [Building the compiler](#building-the-compiler)
- [Repository layout](#repository-layout)
- [Making changes](#making-changes)
- [Running the test suite](#running-the-test-suite)
- [Writing tests](#writing-tests)
- [Commit messages](#commit-messages)
- [Pull requests](#pull-requests)
- [Code of conduct](#code-of-conduct)

## Overview

Prismio is a self-hosted systems language: the lexer, parser, semantic analysis, allocation inference and IR generator are written in Prismio, in `.psm` files under `src/`. Most contributions are Prismio.

The LLVM backend and the runtime are C, under `runtime/` (see [C_CODE_STYLE.md](C_CODE_STYLE.md)). You only touch them for a backend or runtime change. The compiler produces LLVM IR, optimises and generates machine code in process with the LLVM it links (AArch64, X86 and WebAssembly), and hands the object to the system linker.

Because the compiler builds itself, you build it with an installed Prismio. A machine with none starts from a seed, LLVM IR pinned by hash in `bootstrap/zstage.json`.

## What to work on

Issues labelled [good first issue](https://github.com/prismio-lang/prismio/labels/good%20first%20issue) are the place to start, and [help wanted](https://github.com/prismio-lang/prismio/labels/help%20wanted) marks work the maintainers would like a hand with. [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md) lists what is open, with a reproducer for most entries.

Useful areas:

- Compiler bugs: wrong IR, parser edge cases, diagnostics that point at the wrong place.
- Language features that fit the design. Open an issue first, because a new construct usually touches the parser, the checker, allocation inference and the formatter.
- Tests: `.psm` fixtures for behaviour that has none.
- Platform support: the Windows paths get the least use.
- Documentation: comments and examples in the source, and the docs site in the sibling `website` repository.

## Prerequisites

| Dependency | Version | Notes |
|---|---|---|
| Prismio | 0.3.0 or later | [Install a release](README.md#install). With no release for your platform, see [Building from a seed](#building-from-a-seed) |
| Python | 3.9 or later | Runs setup, the test engine and the packaging scripts |
| A system C toolchain | any recent one | The platform linker and C library: Xcode Command Line Tools on macOS, `build-essential` on Linux, Visual Studio's C++ tools on Windows |
| LLVM | 23.1.5, pinned | `python3 tools/setup.py` downloads it into `third_party/llvm`. Do not install one yourself |

`python3 tools/setup.py` probes the C toolchain by compiling and linking a program, and says what is missing. `--install-system-deps` installs it after asking. It then runs `tools/setup_llvm.py`, which downloads the pinned LLVM, checks its SHA-256 and prepares it (about 2.5 minutes the first time, nothing after that). The compiler links this LLVM statically and ignores any other on the machine, so a Homebrew or apt upgrade cannot break a built compiler. `--llvm-dir <path>` adopts a local build instead, for platforms with no release archive.

## Getting started

1. Fork the repository on GitHub.
2. Clone your fork:
   ```bash
   git clone https://github.com/<your-username>/prismio.git
   cd prismio
   ```
3. Create a branch:
   ```bash
   git checkout -b my-change
   ```
4. Set up and build ([next section](#building-the-compiler)).
5. Make your change, run the tests, and open a pull request against `main`.

## Building the compiler

The checkout is a Prismio project, and its commands are declared in [`build.ums`](build.ums). With a release installed:

```bash
python3 tools/setup.py
prismio build
```

The first `prismio build` has the installed Prismio compile this checkout into its own compiler, `.prismio/build/release/prismio`, called the project host. After that, `prismio` run inside the checkout forwards to the host, which reads the whole of `build.ums` and builds the next candidate. The installed compiler reads only the first `toolchain` block of the manifest, so syntax added since your release is handled by the host.

Editing `src/` and running the tests proves nothing until you have built a compiler from your change. The compiler is written in itself, so each build takes an existing compiler as input.

| Command | What it does |
|---|---|
| `prismio build` | Builds the project host. `--profile debug` builds an -O1 compiler with debug info and overflow checks into `.prismio/build/debug/` |
| `prismio stdlib` | Refresh the release toolchain's standard library and runtime after editing `std/` or `runtime/` |
| `prismio stdlib-check` | Validate `std/build.ums` and show its exports without repackaging |
| `prismio suite` | The test suite, for the fast loop |
| `prismio verify` | Every test on a package, source lists, externs, and the AIF and PIR differentials |
| `prismio gate` | Lint, then the full release gate on a packaged candidate |
| `prismio bench` | The cross-language benchmark suite |
| `prismio bootstrap` | Builds generations `build/gen0` to `build/gen2` from a compiler on the machine, else from the pinned seed |

Run the standard-library commands from the checkout root. The compiler's `after` step packages
`std/build.ums` beside the selected compiler as `stdlib/stdlib.index` and per-module `.plib` files.
Application builds resolve `std` from that toolchain and link the modules they use. Project
dependencies declared with `path(...)` are still built into the consuming project's `lib/`.

Do not run `prismio build` or edit `src/`, `std/` or `runtime/` while the suite is running. Fixtures and harness tests compile the working tree, and the cache keys hash it while the run is going.

### Two generations before believing it

A compiler that links may only have linked because the old one built it. The second generation is the first one built by your change, and if the two disagree about the IR they emit, that is a real bug even when every test passes. One command builds both and checks:

```bash
prismio bootstrap
```

It builds `build/gen0` to `build/gen2` and, when it starts from a compiler already on the machine, fails with `no fixed point` if gen1 and gen2 differ. `prismio gate` runs the same check before every push.

`build/gen2 --version` prints the compiler directory and the standard library it resolves, which is the quickest way to check you are running what you think. A compiler you test by hand needs any name but `prismio`, because that name is a launcher that forwards by basename.

### Building from a seed

On a platform with no release, or a machine with no Prismio at all:

```bash
python3 tools/setup.py
python3 tools/bootstrap_chain.py
```

The seed is LLVM IR for an earlier compiler, and it is how a machine with no Prismio builds its first one. It is not in git. `bootstrap/zstage.json` pins it by SHA-256, and the script downloads it, checks it and caches it per user in `~/.cache/prismio/stage0/`. [PORTING.md](PORTING.md) explains why this works on any target.

### If your change needs a new seed

A new seed is needed when `src/` starts to use something the pinned seed cannot build, such as a new piece of syntax. Teaching the compiler a feature does not need one. Only using the feature inside `src/` does. Cutting and publishing a seed is a maintainer step (`prismio seed`, then `prismio seed publish`), because publishing writes to the project's mirrors. So a feature that `src/` would want to use lands in three commits:

1. The feature itself, with `src/` not using it yet. This is your pull request.
2. A new seed, cut and published by a maintainer, with `bootstrap/zstage.json` repinned.
3. `src/` migrated to use the feature.

You do the first part, and you prepare the third without committing it. Send the migration as a separate patch with your pull request:

- Do not change `src/` to use the new feature in the pull request. It would not build for anyone who starts from the pinned seed.
- Build your own host from the pull request (`prismio build`), then make the `src/` changes that use the feature on top of it, as one commit with its own message. Run `prismio suite full` with that commit applied. `prismio gate` fails its seed checks until the new seed exists, so run it on the pull request without the migration.
- Export the migration with `git format-patch -1` and attach the `.patch` file to the pull request. Do not commit it to the branch.

A maintainer merges the pull request, cuts and publishes the seed, then applies your patch with `git am`. That keeps you as the author of the migration commit. If the patch needs changes first, the maintainer credits you with a `Co-authored-by:` trailer.

A change that only removes syntax, or adds a feature `src/` has no use for, needs none of this. Never commit a seed: `bootstrap/zstage.json` is repinned only after `prismio seed publish` has put the seed on the mirrors. See [CODE_STYLE.md](CODE_STYLE.md).

## Repository layout

| Path | Contents |
|---|---|
| [`src/`](src/) | The compiler: lexer, parser, semantic analysis, allocation inference (`aif/`), IR generation |
| [`std/`](std/) | The standard library |
| [`runtime/`](runtime/) | The C runtime, and the LLVM C API backend the compiler calls through `src/ir/bridge.psm` |
| [`lsp/`](lsp/) | The language server, a program of its own |
| [`ums/`](ums/README.md) | UMS, the build manifest and its resolver |
| [`tests/`](tests/) | `.psm` fixtures and `harness/`, run by `prismio suite` |
| [`benchmarks/`](benchmarks/README.md) | Prismio, C++ and Rust versions of each workload |
| [`bootstrap/`](bootstrap/) | The pin of the seed |
| [`tools/`](tools/) | Bootstrap, packaging, the release gate, lint, LLVM setup, the test engine and the AIF oracle |
| [`docs/`](docs/) | Plans and design notes, and [`docs/aif/`](docs/aif/README.md), the memory model's specification |

A module's import path is its location: `src/ir/expr.psm` is `import ir.expr`, and `import ir.*` takes every module in the package. Paths are relative to `src/`, never to the importing file.

The compiler runs a semantic analysis pass (`src/sema/`) between parsing and IR generation. It type-checks and enforces the move, borrow and drop rules before any IR exists.

## Making changes

- Compiler code lives under `src/`. Read [CODE_STYLE.md](CODE_STYLE.md) before writing `.psm`, and [C_CODE_STYLE.md](C_CODE_STYLE.md) before writing `runtime/*.c` or `runtime/*.h`.
- Prefer small, focused changes. A pull request that fixes one thing is easier to review than one that fixes several.
- Add or update tests for any behaviour you add or fix.
- Keep comments accurate. A comment that no longer matches the code is worse than none.
- Do not commit build output (`.exe`, `.o`, `.ll`). `.gitignore` covers them.
- When you add or change a runtime symbol, the wrapper in `std/` and its contract are part of the change. Applications use `std.*`; `extern fn` is for foreign code.
- An allocation returned to Prismio from C goes through `rt_base_alloc`. A temporary the runtime frees itself does not. The seam is in `runtime/prismio_runtime.h`, and [C_CODE_STYLE.md](C_CODE_STYLE.md) explains why mixing them corrupts memory.
- The LLVM targets are listed twice, in `runtime/prismio_llvm.h` and `tools/setup_llvm.py`. `prismio lists` fails if they disagree.

A change that should not alter the compiler's behaviour must produce byte-identical output for every program in `tests/` and `benchmarks/hosted/prismio/`. `prismio suite` shows this: such a change is one whose run is all cached.

## Running the test suite

`prismio suite` runs the test engine (`tools/testkit`) against a copy of the project host. It builds and runs every `tests/test_*.psm`, checks that every `tests/neg_*.psm` is rejected for the stated reason, and runs the harness tests in `tests/harness/`.

Pick the profile by what the change is:

| Profile | Use it | Cache |
|---|---|---|
| `prismio suite smoke` | After each edit (about 10 seconds) | Read and write |
| `prismio suite` | While working: every test, skipping only what a cache key proves unchanged | Read and write |
| `prismio suite full` | Before committing anything under `src/`, `runtime/`, `std/`, `tools/testkit/` or `tests/` | Write only |
| `prismio verify` | Before merging a feature | Write only |
| `prismio gate` | Before every push | Write only |

A cached pass is not a run. Only `full`, `verify` and `gate` back the claim that the suite passes. `smoke`, `dev` and any filtered run (`-k`, a test name, `--suite`, `--tag`, `--changed`) say so on their last line, and your pull request should too.

Names, or parts of names, select tests: `prismio suite test_set_api`, `prismio suite -k lsp`. `prismio suite --list` lists them, and `prismio suite affected` explains which tests a diff is expected to move. `PRISMIO_TEST_JOBS=1` runs one test at a time, which is what to try when a failure looks like interference. `--repeat N` reports flaky tests.

One test is a known exception: `test_287_multi_statement_fill` disagrees under the PIR interpreter ([docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md)). Do not add to that list without a maintainer's word.

Format the `.psm` files you change with the compiler's formatter:

```bash
prismio fmt file.psm --check   # report what would change
prismio fmt file.psm --write   # rewrite it
```

It also takes folders, `build.ums`, `--range <from>:<to>` and `--stdin`. Format your own files rather than whole directories: some existing files do not match the formatter yet, so a directory-wide `--write` adds unrelated changes to your diff.

`prismio gate` runs lint, and CI checks a simpler baseline for every source file (`.psm`, `.c`, `.h`, `.py` and others): LF endings, no trailing spaces, one final newline. A mismatch is a warning. There is no `prismio` command for these two yet, so to run them on their own:

```bash
python3 tools/format_sources.py --check   # --write fixes it
python3 tools/lint.py
```

Lint fails only on real problems: a syntax error, a tab in Prismio source, a bad diagnostic code.

## Writing tests

A new file fixture is one of:

- `tests/test_<description>.psm`, with `@test` functions and no `main`, or with a `main` that exits 0 when the whole program is the subject. `// expect-trap: <arg> => <message>` and `// expect-output: file.out` state what a run must do.
- `tests/neg_<description>.psm`, with `@expect("P4xxx", message: "...")` on the code the compiler must refuse. Use `// expect-error:` substrings only for what `@expect` cannot state.

An optional `// test: suite=... tags=... resources=... cache=never` header sets how the engine treats the file. Use `cache=never` for a program whose result depends on timing, racing threads or the machine.

A harness test goes in `tests/harness/<suite>.py` with `@harness_test(suite=..., resources=..., reads=..., timeout=...)` from `testkit.api`. It writes only under `scratch()`, never into `tests/` or the checkout. It is never cached until it declares `reads` (`reads=[]` for none) and passes `prismio suite full --audit`.

Each test should cover one clearly scoped behaviour, have a filename that names it, and need nothing beyond `tests/utils.psm`.

## Commit messages

The subject says what the commit does, as a plain sentence in the imperative, and names the area first when that helps. Keep it under about 72 characters and leave off the trailing period:

```
std: drop std.collections
Refuse moving a field out of a Vec element (P4140)
runtime: include <sys/stat.h> on Windows
```

Use the area the change lives in (`std`, `runtime`, `lsp`, `docs`, `tools`, `tests`, a pass such as `sema` or `aif`), or none when the change reads fine without one. Quote a diagnostic code in the subject when the change adds or moves one.

The body is where the reasoning goes. Say what was wrong, what you changed and why, what you measured, and which test profile ran (`full`, `gate`), so a reader knows how much the pass is worth. Behaviour-preserving changes should say whether the compiler's output stayed byte-identical. Wrap the body at about 72 columns and use plain text, not Markdown.

Reference an issue at the end of the body with `Closes #<number>` or `Relates to #<number>`. There is no sign-off line: a contribution is licensed under Apache-2.0, as section 5 of [the license](LICENSE) provides.

Commit by naming paths. Do not use `git add -A` or `git commit -a`.

## Pull requests

- Open an issue first for anything larger than a bug fix, a test or a doc change, so the design is agreed before the code exists.
- Open the pull request against `main`, and keep it to one feature or fix.
- Write the title as the commit subject, because pull requests are squash-merged: `main` gets one commit per pull request, with the title as its subject and the description as its body. Put the same content in the description that a commit body carries.
- Say how you tested it, and name the profile that ran. A cached or filtered run says so.
- Link the issue with `Closes #<number>` or `Relates to #<number>`.
- Run `prismio gate` and confirm it is green before requesting review. CI does not run on push; a maintainer starts it by hand.
- Answer review comments with follow-up commits. They are squashed at merge, so there is no need to rewrite history. If you do force-push after review has started, say so in a comment.
- Keep your branch current by rebasing on `main`, not by merging `main` into it.

A pull request that adds language behaviour without tests is unlikely to be merged.

## Code of conduct

This project follows the [Contributor Covenant](https://www.contributor-covenant.org/). Report unacceptable behaviour to the maintainers by opening a private security advisory or emailing the address in [SECURITY.md](SECURITY.md).
