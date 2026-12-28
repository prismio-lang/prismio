## Code style

Read [CODE_STYLE.md](CODE_STYLE.md) before writing `.psm`, and
[C_CODE_STYLE.md](C_CODE_STYLE.md) before writing `runtime/*.c` or `runtime/*.h`.
Follow them.

Two C-side invariants are worth repeating here, because both fail as a *violation*
rather than a leak — corruption, not lost bytes:

- **An allocation returned to Prismio goes through `rt_base_alloc`**, and an
  internal temporary this runtime frees itself does not. The seam is in
  `runtime/prismio_runtime.h`. **The two worlds are one-way**: a slab allocator sits
  behind the seam (docs/ALLOCATOR_PLAN.md), so a seam block is released only by
  `rt_free`/`rt_base_realloc`, never libc `free`/`realloc`; a libc block may reach
  `rt_free`. Runtime sources spell libc's release `tmp_free`/`tmp_realloc` and poison
  the bare names, and the gate for a missed one is `slab_free_shim` (an empty log).
- **`produce(f)` versus `alias` is not a guess, and `f` is read.** A function
  returning a pointer into `argv` (as `cli_arg` did) is `alias`; declaring it
  `produce` hands `argv` to the deallocator. A runtime function that returns a seam
  block is `produce(rt_free)`; `produce(free)` means libc `free` (a `String` result is
  copied in and `free` called at once).

## The seed is not in git: `bootstrap/zstage.json` pins it

A machine with no Prismio builds its first compiler from the **seed**, LLVM IR for an earlier
compiler. Git holds only `bootstrap/zstage.json`: the seed's SHA-256 and size, the commit it was
cut from, and the mirrors that serve `<hash>.ll.xz` (R2 at `bootstrap.prismio.org`, plus the
`seeds` release of `prismio-lang/prismio-bootstrap`). The bytes are cached per user in
`~/.cache/prismio/stage0/` (`PRISMIO_CACHE_DIR` overrides). **The seed is never committed or
pushed to git** (`.gitignore` covers `*.ll`; never force one in). Commit by naming paths, never
`git add -A` / `git commit -a`. Mirrors and cache: the docstring of `tools/stage0_store.py`.

When `src/` wants something the pinned seed does not understand:

```
1. teach the frontend; src/ does not use it yet    → commit A
2. prismio bootstrap                               (build/gen2 from A)
3. prismio seed                                    (cut, check it bootstraps, repin zstage.json; refuses a dirty src/ std/ runtime/ build.ums)
4. prismio seed publish                            (R2 + GitHub mirror, downloaded back and hash-checked; maintainer's word)
5. git commit bootstrap/zstage.json                → commit B, a few-line diff
6. use the feature in src/                         → commit C, any time later
```

- Teaching or removing syntax needs no cut; only `src/` *using* something the pin lacks does. A
  breaking change is teach-beside, cut, migrate `src/`, delete the old form.
- A cut writes only this machine's cache and the pin. **Never push a pin before publishing it**:
  the gate's `stage0_published` check refuses one that a mirror does not serve.
- `prismio seed status` shows the pin and where it is; `prismio seed verify` re-cuts from
  `built_from` and compares; `prismio seed fetch` fills the cache (before going offline).
- `prismio bootstrap` may start from a compiler already on the machine instead of downloading
  (`tools/bootstrap_chain.py`), so **a successful bootstrap does not show the pin still builds
  `src/`**. The gate's `seed` check and CI do: `tools/bootstrap.py --seed` only ever means the pin.
- gen0 links this tree's `runtime/*.c`: a runtime function the pinned seed calls keeps its name
  and arity until the pin moves past it.

## Runtime surface

[The runtime surface](https://developers.prismio.org/runtime/supported-surface) is the map of what a program can call. Applications use
`std.*`; `extern fn` is for foreign code an application brings itself, not for
reaching into the Prismio runtime. When you add or change a runtime symbol, the
wrapper and its contract in `std/` are part of the change.

The documentation is a **sibling repository**, `../website`, not in this tree:
`apps/docs` for users and `apps/developers` for compiler contributors. Both have
compiler-checked examples — after a language or library change, run in each app
(the compiler must be a packaged toolchain, not a bare `build/gN`):

```bash
cd ../website/apps/docs && PRISMIO_INTERNAL_HOSTED=1 PRISMIO=<toolchain>/bin/prismio node scripts/verify-doc-examples.mjs
```

Two rules from it are load-bearing enough to repeat here, because breaking either one
fails a generation later with nothing pointing at the cause:

- **The pinned seed must be able to build `src/`.** New syntax lands in two steps — teach the
  frontend, cut and publish a seed (`prismio seed`, `prismio seed publish`) and commit the pin,
  *then* use it in `src/`.
- **A behaviour-preserving change must produce byte-identical compiler output** for
  every program in `tests/` and `benchmarks/hosted/prismio/`. Verify with two generations to a
  fixpoint and `prismio verify` (every test, uncached, plus the AIF and PIR differentials).
  `prismio suite` (`dev`) shows the same thing for free: a behaviour-preserving change is one
  whose run is all `cached K2`, and any fixture it *executes* is one whose IR moved.

## Commands

Everything is a project command from `build.ums`, run from the checkout:
`prismio build` (the compiler this checkout runs, `.prismio/build/release/prismio`; `release` is the
default profile, `--profile debug` an -O1 one with debug info, to step through),
`prismio suite [profile]` (the test engine, below), `prismio verify` (the `verify` profile:
every test on a package, lists, externs, both differentials, corpus), `prismio gate` (the `gate`
profile: lint, then a packaged candidate through every test and the self-hosting checks;
run it before every push; CI does not run on push, it is started by hand with `gh workflow run ci.yml --ref main`), `prismio release` (the archive and `.sha256` for this
host), `prismio bench`, `prismio bootstrap` (gen0 to gen2, starting from the cached pinned seed, else a
compiler on this machine that reaches a fixed point, else the downloaded seed; `--seed` for the pin only,
`--promote` also installs gen2 as the local toolchain, `.prismio/build/release/prismio`) and
`prismio seed` (cut a seed from `build/gen2`, check it bootstraps, repin `bootstrap/zstage.json`; publishes nothing). The
`.py` files under `tools/` are what they call; reach for them directly only when a command cannot (a
machine with no `prismio` yet: `python3 tools/bootstrap.py --seed --out build/gen0`).

Four hazards, each of which has cost a session:

- **Never run `prismio build`, or edit `src/`, `std/` or `runtime/`, while a suite runs.**
  The suite tests a copy of the toolchain and the `ums` tests use a copy of the checkout, so
  the host is no longer moved; but fixtures and harness tests still compile the working tree,
  and the cache keys hash it while the run is going.
- **A feature `src/` needs must be installed as the host first.** Teach the compiler,
  build it, cut a seed (`prismio seed`), install that generation as the
  host, *then* use the feature in `src/`. The old host cannot build a tree that needs
  something it lacks.
- **Name a test compiler anything but `prismio`.** It is a launcher that forwards by
  basename; set `PRISMIO_INTERNAL_HOSTED=1`. A fixpoint is read in the IR
  (`gen build src/main.psm -o x.ll`, twice), never in the binary.
- **The LLVM targets are written twice**: `PRISMIO_LLVM_TARGET_LIST` in
  `runtime/prismio_llvm.h` and `TARGET_COMPONENTS` in `tools/setup_llvm.py`
  (AArch64, X86, WebAssembly). `tools/check_source_lists.py` fails if they disagree;
  adding a target is both lists plus `default_target_cpu` and the targets docs page.

## Tests

The test engine is `tools/testkit/` (how to use it: the developer docs' testing overview; design and
measured numbers, removed from the tree: `git show 3df157c:docs/TEST_ORCHESTRATION_PLAN.md`).

**While iterating, run only what the change affects**: the targeted probe or fixtures, `prismio suite
smoke`, or `prismio suite -k <pattern>`. The full suite slows every iteration and is not run per edit or
per commit. Run it once, when the whole section of work is finished, before merging to `main`.

Pick the profile by what the change is, and say which one ran:

| Profile | Use it | Cache |
|---|---|---|
| `prismio suite smoke` | after each edit (~10 s, 37 tests) | read/write |
| `prismio suite` (`dev`) | while working: every test, skipping only what a key proves unchanged | read/write |
| `prismio suite full` | once a whole section of work is finished, before merging it to `main` | write-only |
| `prismio verify` | before merging a feature (it covers `suite full`) | write-only |
| `prismio gate` | before every push | write-only |
| `prismio suite release` | release candidates, with `RELEASE.md` | write-only |

- **A cached pass is not a run.** Only `full`, `verify`, `gate` and `release` back a claim that
  "the suite passes"; `smoke`, `dev` and any filtered run (`-k`, patterns, `--suite`, `--tag`,
  `--changed`) say so on their last line, and so must your report. `--no-cache` turns it off;
  `prismio suite affected` explains what a diff is expected to move.
- **Skipping is decided by cache keys alone, never by which files changed.** `--changed` widens to
  every test for any edit under `src/`, `runtime/`, `std/`, `lsp/` or the engine. Do not add a
  path-to-test shortcut that skips.
- **A new file fixture** is `tests/test_*.psm` (`@test` functions and no `main`, or a `main` that
  exits 0 when the whole program is the subject: `// expect-trap: <arg> => <message>`,
  `// expect-output: file.out`) or `tests/neg_*.psm` (`@expect("P4xxx", message: "…")` on the code
  that is refused; `// expect-error:` substrings only for what `@expect` cannot state). An
  optional `// test: suite=... tags=... resources=... cache=never` header; use `cache=never` for a
  program whose result depends on timing, threads racing or the machine.
- **A new harness test** goes in `tests/harness/<suite>.py` with
  `@harness_test(suite=..., resources=..., reads=..., timeout=...)` from `testkit.api`. It writes
  only under `scratch()`, never into `tests/` or the checkout. It is never cached until it declares
  `reads` (`reads=[]` for none) and passes `prismio suite full --audit`; an undeclared read is a
  stale pass waiting to happen. Shared state is a resource: `{"project_host": EXCLUSIVE}`,
  `objcache`, `qemu`, `quiet` (timing tests), plus `cpu` tokens and a `mem` budget in MB.
- **`PRISMIO_TEST_JOBS=1`** runs one test at a time; reach for it when a failure looks like
  interference. `--repeat N` reports flaky tests; nothing is ever retried silently.
- **Known exception:** `test_287_multi_statement_fill` disagrees under the PIR interpreter
  (pre-existing; `PIR_KNOWN` in `tools/testkit/checks.py`, `docs/KNOWN_ISSUES.md`). Do not add to
  that list without the maintainer's word; remove the entry when it is fixed.
- Results live in `.prismio/test-cache/` (untracked); `--cache-clear` empties it.

## Before a release

A tag builds from whatever its `bootstrap/zstage.json` pins, so a release needs no cut of its
own. The full procedure is `RELEASE.md`.

## graphify

This project has a knowledge graph at graphify-out/ with god nodes, community structure, and cross-file relationships. `graphify update .` builds it from the tree. It is **local and untracked** (`.gitignore`): nothing in `graphify-out/` is ever committed.

Rules:
- For codebase questions, first run `graphify query "<question>"` when graphify-out/graph.json exists. Use `graphify path "<A>" "<B>"` for relationships and `graphify explain "<concept>"` for focused concepts. These return a scoped subgraph, usually much smaller than GRAPH_REPORT.md or raw grep output.
- If graphify-out/wiki/index.md exists, use it for broad navigation instead of raw source browsing.
- Read graphify-out/GRAPH_REPORT.md only for broad architecture review or when query/path/explain do not surface enough context.
- After modifying code, run `graphify update .` to keep the graph current (AST-only, no API cost).

## Where the project's state lives

- **`RELEASE.md`** — how to ship, in order, and what must be green first.
- **`docs/*_PLAN.md`** — the planners/todo. Root is not the place
  for a new handoff or spec; a plan goes in `docs/`.
- **`docs/spec/`** — specifications of the compiler as built (`PIR.md`, the middle IR). Keep them in step
  with the code.
- **`docs/KNOWN_ISSUES.md`** — what is open, with enough of each to act on.
- **`docs/aif/`** — the memory model's specification and design record. Measured decisions
  and rejected experiments are the developer docs' *Performance decisions and rejected
  experiments* page; the raw experiment records (`aif/evidence/`, removed 2026-10-07) are in Git
  history, see `docs/aif/README.md`.
- **The docs site's release pages** (`../website/apps/*/content/releases/`) — what
  shipped. There is no `CHANGELOG.md`.
