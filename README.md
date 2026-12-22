<p align="center">
  <img src="https://www.prismio.org/icons/prismio-banner.png" width="140" alt="Prismio"/>
</p>

---

<p align="center">
A compiled, statically typed language where the compiler decides how memory is managed.<br/>
No tracing garbage collector, no <code>free</code>, no lifetime annotations.
</p>

<p align="center">
<a href="https://prismio.org">Website</a> ·
<a href="https://docs.prismio.org/">Documentation</a> ·
<a href="https://docs.prismio.org/releases">Release notes</a> ·
<a href="https://github.com/prismio-lang/prismio/issues">Issues</a> ·
<a href="CONTRIBUTING.md">Contributing</a>
</p>

---

Prismio compiles to native code through LLVM. Its compiler is written in Prismio and
builds itself to a byte-identical fixpoint.

You write ordinary code. For every allocation site the compiler picks the cheapest
management strategy it can prove safe: the stack, a region freed in bulk, a single owner
with a deterministic free, or a reference count. It shows you each decision and can check
them against a real run.

> **Status: 0.3.0.** The language and standard library can still change in incompatible
> ways before 1.0. Read the [release notes](https://docs.prismio.org/releases/0.3.0) before
> upgrading a program written for an earlier version.

## Install

macOS and Linux:

```bash
curl -fsSL https://prismio.org/install.sh | sh
```

Windows: download the archive for your machine from the
[latest release](https://github.com/prismio-lang/prismio/releases/latest), unpack it, and
put its `bin` directory on `PATH`.

The compiler carries its own LLVM but links programs with the system linker, so you also
need the platform's C tools:

- **macOS:** Xcode Command Line Tools (`xcode-select --install`)
- **Linux:** `cc` and the C library headers (`build-essential` on Debian and Ubuntu)
- **Windows:** Visual Studio Build Tools with the Desktop development with C++ workload

Check the install:

```console
$ prismio --version
prismio 0.3.0
llvm 23.1.5
compiler /home/user/.prismio/bin
stdlib /home/user/.prismio/stdlib
```

Platform notes:

- Archives are named `prismio-[version]-[os]-[arch]`. Each has a `.sha256`. They are not signed.
- CI builds and tests every archive on its own platform: macOS arm64, Linux x64 and arm64,
  and Windows x64 and arm64.
- The Linux compiler needs glibc 2.38 or later; the programs it builds need glibc 2.34. On
  macOS the compiler needs 14 or later and the programs it builds need 11 or later.
- Development happens on macOS and Linux, so Windows is the least exercised platform.
  Details are in [KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md#platform).

## A first look

This counts the words in a sentence and prints the two most common:

```rust
import std.io

struct Count {
    word: String
    n: Int
}

fn countWords(text: String) -> Vec<Count> {
    let mut seen = HashMap<String, Int>()
        
    for word in text.split(' ') {
        seen.set(word, seen.getOr(word, 0) + 1)
    }

    let mut counts: Vec<Count> = []
    
    for word in seen.keys() {
        counts.push(Count { word: word, n: seen.getOr(word, 0) })
    }
    
    counts.sortBy(|a: Count, b: Count| b.n - a.n)
    return counts
}

fn main() {
    let text = "the cat saw the dog and the cat ran"
    let counts = countWords(text)
    for i in 0..<2 {
        println("${counts[i].word}: ${counts[i].n}")
    }
}
```

```console
$ prismio run words.psm
Built words
the: 3
cat: 2
```

The program allocates a map, a list and several strings, and no line of it frees them. Ask
the compiler what it decided:

```console
$ prismio aif words.psm
Storage plan
  Stack                   1
  Arena                   1
  Scoped heap             2
  Unique heap             17
  Shared heap             0
  Cycle-managed heap      0
  Cross-thread heap       0
```

Then run it with the inference checked against every allocation and release:

```console
$ prismio run words.psm --verify
...
aif-verify: 31 allocated, 31 released, 0 leaked, 0 violation(s)
```

To start a project instead of a single file:

```console
$ prismio init hello && cd hello
$ prismio run
Hope you have a wonderful day!
```

## How it compares

- **Rust** also frees memory without a collector, but you describe ownership with
  lifetimes. Prismio infers it, and uses a reference count where it cannot prove
  anything cheaper.
- **Go** and other managed languages run a tracing garbage collector over the whole heap.
  Prismio has no such collector. Where the compiler finds that a type can form a reference
  cycle, it uses reference counting with a cycle collector for those allocations only.
- **C and C++** leave every `free` to you. In Prismio the compiler places them, and
  `--verify` reports leaks and most mistakes, though not every read of a freed `String` or `Vec`.

`prismio aif` shows what the compiler chose for each allocation, and `--why=<ID>` says why.

## The memory model

Each allocation site gets the cheapest tier the compiler can prove safe:

| Tier | Strategy | Runtime cost |
|---|---|---|
| T0 | stack or register (a fixed-length array is T0 too) | none |
| T1 | region: bump-allocated, freed in bulk | a pointer bump |
| T2 | single owner, moved, freed deterministically | one allocation and one free |
| T3 | shared, non-atomic reference count | a count update when sharing survives analysis |
| T4 | atomic reference count, or cycle collection | the only real overhead, and rare |

The design rule is that what the analysis cannot prove should cost performance, not
correctness. The compiler does not meet it everywhere yet: a few programs that use no unsafe
feature still compile and read freed memory. They are listed, with reproducers, under
[Memory safety](docs/KNOWN_ISSUES.md#memory-safety), so do not treat Prismio as a memory-safe
language before 1.0. `prismio aif --why=<ID>` explains any decision, `--manifest` prints a stable form for CI to diff, and `--verify`
builds a program whose run checks the inference held. The specification is in
[`docs/aif/`](docs/aif/README.md).

The model is still being tightened. Some shapes leak memory instead of releasing it, and
[KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md#ownership-leaks) lists each with a reproducer.

## Performance

On a suite of 72 workloads, each written the same way in Prismio, C++ and Rust, Prismio's
geometric-mean time is **0.68× that of C++ (`clang++ -O3 -flto`) and 0.68× that of Rust
(`-C opt-level=3 -C lto=fat`)**. Peak memory is within 2% of both. This was measured on
2026-12-09 on an Apple M5 (arm64, macOS), with at least 5 runs each
([report](benchmarks/results/report.html), [raw data](benchmarks/results/results.json)).

Prismio is slower than C++ on `gcd_lcm`, `mergesort` and `flat_bitset`, and slower than
Rust on `flat_bitset` and `graph_churn_transfer`. Fifteen more workloads are listed but not
implemented, and are not counted. These are one machine's numbers. The rules that keep the
three versions of each workload the same program are in
[`benchmarks/`](benchmarks/README.md), and `prismio bench` re-runs the suite.
[docs/PERFORMANCE_PLAN.md](docs/PERFORMANCE_PLAN.md) explains where Prismio is slower.

## Language highlights

- Structs, enums with payloads and `match`; generics with trait bounds; closures; `Result`
  and optionals (`T?`).
- `Vec<T>`, `Array<T, N>`, `HashMap<K, V>` and `HashSet<K>`.
- Tasks, `async fn` and `await`, scoped tasks, and typed channels.
- C interop through `extern fn`, with ownership stated at the boundary.
- `--freestanding` builds that link no C library, inline assembly, and per-target blocks
  (`linux { }`, `macos { }`, `windows { }`).
- A language server (`prismio lsp`), a formatter (`prismio fmt`) and DWARF debug info (`-g`).

The [documentation](https://docs.prismio.org/) is the language reference.
[The runtime surface](https://developers.prismio.org/runtime/supported-surface) maps what a
program can call.

## Building from source

The compiler is a Prismio project, so you build it with Prismio. Install the
[0.3.0 release](https://github.com/prismio-lang/prismio/releases/tag/v0.3.0) first (see
[Install](#install)), then:

```bash
git clone https://github.com/prismio-lang/prismio.git
cd prismio
python3 tools/setup.py
prismio build
```

`tools/setup.py` needs Python 3.9 or later. It checks your C toolchain, downloads the pinned
LLVM into `third_party/llvm`, and writes the files `build.ums` reads. The first `prismio build`
compiles this checkout into its own compiler, `.prismio/build/release/prismio`. Later builds
in the checkout run through that compiler, so they use the syntax your tree uses.

The commands that matter are declared in [`build.ums`](build.ums):

```bash
prismio suite     # run the tests, skipping what is proven unchanged
prismio gate      # the full check; run it before every push
prismio bench     # re-run the benchmark suite
```

If no release exists for your platform, `python3 tools/bootstrap_chain.py` builds the first
compiler from a seed pinned in [`bootstrap/zstage.json`](bootstrap/zstage.json). The seed is
not in git; the script downloads it once and checks its hash. [CONTRIBUTING.md](CONTRIBUTING.md)
covers the build loop, the test profiles and the layout of the repository.

## Contributing

Most compiler work is Prismio under `src/`. The runtime and the LLVM backend are C under
`runtime/`. [CONTRIBUTING.md](CONTRIBUTING.md) explains building, testing and what a change
needs before review. Questions and bug reports go to
[GitHub Issues](https://github.com/prismio-lang/prismio/issues).

Report security problems privately, as [SECURITY.md](SECURITY.md) describes.

## License

Apache License 2.0. See [LICENSE](LICENSE).
