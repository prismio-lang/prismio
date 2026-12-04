# Building Prismio on macOS (and Linux)

Prismio is self-hosted: the compiler is written in Prismio. That means building it
on a new platform has a chicken-and-egg problem — you need a `prismio` binary to
compile `src/main.psm`, and macOS has none.

The way out is the seed: LLVM IR for the compiler, generated on a machine that
already had one. `clang` turns it into a native object for whatever host it runs on,
and from there the compiler builds itself. The seed is not in git:
`bootstrap/zstage.json` pins it by SHA-256, and `python3 tools/bootstrap.py --seed`
downloads it, checks it and caches it ([tools/stage0_store.py](tools/stage0_store.py)).

## What you need

| Tool | Where it comes from | Notes |
|---|---|---|
| The macOS SDK and `ld` | Xcode Command Line Tools (`xcode-select --install`) | The linker and C library every program links against |
| LLVM 23.1.5 | `python3 tools/setup_llvm.py` | Downloaded, checksummed and prepared in `third_party/llvm`; no Homebrew LLVM |
| `python3` | Preinstalled | Setup and the test runner |

The build takes `clang` from `third_party/llvm`, never from `PATH`, and that
clang finds the SDK through the `clang.cfg` setup writes beside it. An LLVM you
installed yourself is ignored unless you name it with `PRISMIO_LLVM_DIR`.

## Build it

```sh
git clone <repo> && cd prismio
python3 tools/setup_llvm.py

# gen0: from the pinned seed IR — the only step that needs it.
python3 tools/bootstrap.py --seed --out build/gen0

# gen1 and gen2: each compiler builds the next from src/main.psm.
python3 tools/bootstrap.py --compiler build/gen0 --out build/gen1
python3 tools/bootstrap.py --compiler build/gen1 --out build/gen2
```

### Check you reached a fixed point

`gen1` and `gen2` were built by different binaries, so if they emit byte-identical
IR for the same source, the compiler is reproducing itself exactly and the port is
sound:

```sh
build/gen1 build src/main.psm -o /tmp/a.ll
build/gen2 build src/main.psm -o /tmp/b.ll
cmp /tmp/a.ll /tmp/b.ll && echo "fixed point reached"
```

### Test, package, verify

```sh
python tools/package.py --compiler build/gen2 --out dist/Prismio
python tools/run_suite.py full --compiler dist/Prismio/bin/prismio   # every test, 0 failed
python tools/verify_separation.py --dist dist/Prismio   # expect 11/11
```

`package.py` produces the installed layout the compiler discovers at runtime,
relative to its own location — no environment variables, no hardcoded prefixes:

```
dist/Prismio/bin/prismio
dist/Prismio/lib/runtime/lang_runtime.bc
dist/Prismio/lib/runtime/program_support.bc
dist/Prismio/lib/backend.a     linked into the compiler only
dist/Prismio/lib/runtime.hash  content hash of the runtime sources
dist/Prismio/stdlib/*.plib     one compiled artifact per standard module
```

Install by putting `dist/Prismio/bin` on `PATH`. Keep `bin/` and `lib/` siblings;
that relationship is how `prismio` finds its libraries. Runtime and imported
PLIB bitcode are merged before the final LLVM optimisation pass. Missing runtime
modules are a broken installation; there is no embedded-source fallback.

## Why this works: the IR is target-neutral

The seed carries **no** `target triple` and **no** `target datalayout` line, so
`llc` targets its own host. That is only safe because nothing in the generated IR
is target-dependent:

- every function signature uses `i1`, `i8`, `i32`, `ptr` or `void`;
- no struct is passed or returned by value — the five named struct types are only
  ever reached through pointers, so no platform ABI question ever arises;
- no `byval`, `sret` or `inreg` attributes;
- no target intrinsics and no attribute groups.

Omitting the datalayout rather than hardcoding one is deliberate. A hardcoded
layout string is version-sensitive — the arm64 macOS layout gained `-Fn32` in
LLVM 18 — and a stale one is not diagnosed, it just silently miscompiles. Letting
`llc` derive the layout from the target cannot drift.

Once `gen0` is running, it no longer needs the seed's neutrality: `ir_module_start`
in `runtime/llvm-api-backend.c` emits a triple only when the backend was itself compiled
on Windows, so a macOS-built compiler also emits triple-less IR and `llc` keeps
resolving to the host.

## Cutting a new seed

The seed only needs cutting again when a language or codegen change would stop the
pinned one from compiling the current sources. A stale seed is harmless as long
as the compiler it produces can still build the tree.

```sh
python3 tools/stage0.py --compiler build/gen2     # or: prismio seed
python3 tools/stage0.py publish                   # or: prismio seed publish
```

The cut refuses uncommitted changes to what the seed is built from, a compiler that
is not deterministic, and a compiler that a seed-built one disagrees with. It writes
the IR to your cache and repins `bootstrap/zstage.json`, which is the only part that
is committed. It is the same script on every platform.

## Cross-compiling from Windows

You cannot produce a macOS binary from Windows with this toolchain — linking Mach-O
needs the macOS SDK. A Mac with a clone builds its own from the pinned seed, which is
exactly what the flow above is.

## Troubleshooting

**`no LLVM toolchain configured`** — run `python3 tools/setup_llvm.py`.

**`ld: library not found for -lSystem`** — the SDK moved (an Xcode update that
removed the one `third_party/llvm/bin/clang.cfg` names). Re-run
`python3 tools/setup_llvm.py`, which rewrites it from `xcrun` every time.

**`'stdio.h' file not found`** — Command Line Tools are missing or stale. Run
`xcode-select --install`, then `xcode-select -p` to confirm a valid path.

**Tests pass but `prismio build` fails outside the repo** — you are running the
uninstalled `build/gen2` rather than a packaged toolchain. Only the packaged
layout has `lib/` beside `bin/`; without it the compiler falls back to searching
for `runtime/` sources on disk.
