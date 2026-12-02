# Stage0: the seed out of git

Status: the tools, commands, gate check, CI cache and docs are built, and `bootstrap/seed.ll`
is no longer tracked (2026-12-03). **Not done:** nothing is published, and CI has not run.
What is left is under "What the maintainer sets up" and "Migration".

## Why

`bootstrap/seed.ll` is about 40 MB of IR that was committed in git. 72 versions of it are
62.7 MB of the repository's 94.8 MB pack: two thirds of every clone is old seeds, and each
refresh added another 4–5 MB that never goes away. **The seed is never pushed to git again**
(the maintainer, 2026-12-02).

The build already depends on a download: `tools/setup_llvm.py` fetches 0.9–1.9 GB of pinned
LLVM by URL and SHA-256 before anything compiles. A few MB of seed fetched the same way loses
nothing a clone can do today.

## What does not change

- **The seed itself.** Target-neutral IR for `src/main.psm`, cut with the `rt_seed_*`
  indirections and no `target` lines.
- **The bootstrap.** gen0 from the seed, gen1 and gen2 from `src/`, fixpoint.
- **The rule.** "The committed seed must parse `src/`" is now "the pinned seed must build
  `src/`". New syntax still lands as *teach, cut, then use it in `src/`*.
- **The runtime contract.** gen0 links this tree's `runtime/*.c`, so a runtime function the
  pinned seed calls keeps its name and arity until the pin moves past it.

## The pin

Git holds `bootstrap/zstage.json`; the bytes live in a content-addressed store.

```json
{
  "seed": "sha256:<hex of the IR>",
  "size": 40575785,
  "built_from": "<40-hex commit>",
  "cut": "2026-12-03",
  "host": "darwin-arm64",
  "mirrors": [
    "https://bootstrap.prismio.org/seed/",
    "https://github.com/prismio-lang/prismio-bootstrap/releases/download/seeds/"
  ]
}
```

- **The hash and size are of the uncompressed IR.** A mirror serves `<mirror><hex>.ll.xz`; a
  download is accepted only if it decompresses to exactly `size` bytes with that SHA-256.
  Decompression stops at `size`, so a hostile file cannot fill a disk. Any mirror is as
  trustworthy as any other, a dead one costs only a retry, and neither `verify` nor a
  re-upload depends on two xz libraries compressing identically.
- **xz, not zstd.** Python's `lzma` is in the standard library of the 3.9 the tools run on.
- **`built_from`** is the commit the seed was cut from, a clean tree. `prismio seed verify`
  clones it, cuts there and compares.
- **The cache is per user:** `~/.cache/prismio/stage0/<hex>.ll`
  (`%LOCALAPPDATA%\prismio\stage0` on Windows; `$PRISMIO_CACHE_DIR/stage0` when set). A file
  gets that name only after the check, and is re-hashed each time it is used.

### The store

1. **Primary: a public Cloudflare R2 bucket** behind `bootstrap.prismio.org`. Downloads from
   R2 are free, the domain is ours, and a bucket-lock rule makes `seed/` objects undeletable.
2. **Mirror: one release, `seeds`, in a separate `prismio-bootstrap` repository.** Every
   snapshot is an asset of that one release.

Nothing is ever overwritten: a new snapshot has a new name, and `publish` refuses a mirror
that already serves something else under it.

## The commands

| Command | What it does |
|---|---|
| `prismio bootstrap` | gen0 → gen1 → gen2 from the first start that works (below). `--seed` for the pin only; `--promote`, `--keep`. |
| `prismio seed` | Cuts a seed from `build/gen2`, checks it, stores it in the cache, repins `zstage.json`. Publishes nothing. |
| `prismio seed publish` | Uploads the pinned seed to every mirror and reads each copy back. |
| `prismio seed status` | The pin, whether it is cached, whether each mirror serves it. |
| `prismio seed verify` | Clones `built_from` into a temporary directory, bootstraps it from the pin, cuts there and compares. |
| `prismio seed fetch` | Into the cache only; prints the path (CI, or going offline). |

### Starting without a download

A seed is needed only when no compiler at hand can build the tree. `prismio bootstrap`
(`tools/bootstrap_chain.py`) tries, in order: the cached pin; the promoted project host;
`build/gen2` of an earlier run; an installed `prismio`; the downloaded pin.

- **The attempt is the test.** Neither the pin nor the compiler declares what it can build: a
  version or a "needs" field would be wrong exactly when someone edits `src/`.
- **A local result must reach a fixed point** (gen1 and gen2 emit the same IR), or the next
  start is tried. The final compiler does not depend on where the chain began.
- **A failure is remembered** per start (the cached pin included) and content of
  `src/ std/ runtime/ build.ums`, only once another start has built that content, so a broken
  tree or machine blames nobody. Such a start is tried last. `rm -r` the cache's
  `stage0/rejected/` forgets. A local compiler that does not come back is stopped.
- **It needs no `prismio`:** `python3 tools/bootstrap_chain.py` is the way in, also where the
  installed compiler (0.2.0) cannot read this `build.ums`.
- **Nothing inside the checkout is run without this machine's stamp**, the launcher's rule.
- **`tools/bootstrap.py --seed` still means the pin only.** The gate, CI, `cut` and `verify`
  use it, so a newer local compiler cannot hide a stale pin.

### What a cut guarantees

- **A clean tree** under `src/`, `std/`, `runtime/` and `build.ums`, untracked files included,
  and the same `HEAD` at the end as at the start.
- **A deterministic compiler:** two builds of `src/main.psm` are byte-identical.
- **Location independence.** The compiler records the std library's absolute paths for
  run-time failure messages, so the old seed named the cutting machine's directories (6
  strings, the home directory among them) and could not be reproduced anywhere else. The cut
  renames them to `std/...`, renumbering the constants whose names hashed the old path.
  Two cuts from different directories are byte-identical.
- **It bootstraps, and the compiler given was current.** A compiler is built from the cut
  alone and must emit the cut again. A stale `build/gen2` fails this, which replaces the
  planned "older than `HEAD`" check: it compares content, not timestamps.

### Publishing

R2 needs `PRISMIO_STAGE0_R2_ACCOUNT`, `_ACCESS_KEY` and `_SECRET`, signed with SigV4 in
standard-library Python (checked against AWS's published examples; **not yet against R2**).
The GitHub mirror uses `gh release upload`, without `--clobber`. A mirror whose credentials
are missing is skipped and named; `publish` fails if any upload fails or none serves the file.

## The workflow

When `src/` wants something the pinned seed does not understand:

```
1. teach the frontend                    commit A  (src/ does not use it yet)
2. prismio bootstrap                     build/gen2 from A
3. prismio seed                          cut, check, repin zstage.json
4. prismio seed publish                  R2 + GitHub mirror, read back
5. git commit bootstrap/zstage.json      commit B  (a few-line diff)
6. use the feature in src/               commit C, any time later
```

- **Teaching needs no cut.** Several features can be taught and covered by one.
- **Removing syntax needs no cut.** For a breaking change: teach the new form beside the old
  and cut; migrate `src/`; then delete the old form.
- **A release needs no cut of its own.** A tag builds from whatever its `zstage.json` pins.

## The code

| File | What it holds |
|---|---|
| `tools/stage0.py` | `cut`, `publish`, `status`, `verify`, `fetch`. |
| `tools/stage0_store.py` | The pin, the cache, download and hash check, mirror fallback, R2 and `gh` upload. |
| `tools/download.py` | The resuming download `setup_llvm.py` and the store share. |
| `tools/bootstrap.py` | One generation. Bare `--seed` resolves the pin; `--seed <path>` takes `.ll` or `.ll.xz`. |
| `tools/bootstrap_chain.py` | `prismio bootstrap`: chooses the start, builds gen0 to gen2, checks the fixed point. |
| `tools/refresh_seed.py` | Deleted: `stage0.py cut` replaces it. |
| `tools/testkit/checks.py` | `seed` builds from the pin; `stage0_published` (gate) downloads it from every mirror. |
| `tests/harness/seed.py` | The `seed` suite: the whole life of a pin in a small repository with a stub compiler. |
| `.github/workflows/ci.yml` | Caches the seed by `hashFiles('bootstrap/zstage.json')`; the neutrality grep runs on the fetched seed. |
| `.githooks/pre-commit` | Deleted, with `PRISMIO_ALLOW_SEED_COMMIT`: no seed is tracked, and `.gitignore`'s `*.ll` keeps one out. |
| `tools/setup.py` | `--check` reports whether the pin is cached. Its next step is `python3 tools/bootstrap_chain.py`: a fresh machine has no `prismio` to run. |

## Migration

1. **The first pin is a new cut of `e6cff46`,** not the committed `seed.ll`: the seed committed
   at `d6fe183` cannot build `HEAD`, which uses 0.3.0 manifest forms. It was cut in a clean
   clone, and gen2 built from the pin emits the same IR as gen2 built from the working tree's
   uncommitted `seed.ll`.
2. The tools, gate check, CI cache and commands land, and `seed.ll` leaves the index. **Do not
   push this before step 3**: a pin that no mirror serves cannot be bootstrapped anywhere but
   on the machine that cut it.
3. **Publish:** `prismio seed publish`, then `prismio seed status`.
4. **Run CI** on all three platforms: the first bootstrap from the pin on Linux and Windows.
   The seed that was tracked could not build `HEAD`, so deleting it did not wait for this.
5. **Optional, and the maintainer's call:** remove the old seeds from history with
   `git filter-repo --path bootstrap/seed.ll --path bootstrap/prismio-seed.ll --invert-paths`.
   This rewrites every commit and both release tags, needs a force push, and changes the
   commit ids `built_from` names, so cut and pin again afterwards.

## Decided against

- **Compressed seed still in git** (Zig's `zig1.wasm`): growth drops about 10×, but the
  history still grows with every cut.
- **One GitHub release per snapshot in this repository:** clutters Releases with
  non-versions.
- **An orphan `seeds` branch:** `git clone` fetches every branch, so the bloat returns.
- **Git LFS:** every contributor installs it, and CI downloads count against LFS bandwidth.
- **GHCR / OCI artifacts:** works, but needs `oras` or the registry's token handshake for a
  plain download.
- **Prebuilt binaries as the snapshot:** about 30 MB × 5 platforms per cut, and a new
  platform still needs the IR.
- **`cfg(bootstrap)`-style dual code in `src/`:** needs conditional compilation and two copies
  of every such spot. Snapshots are cheaper.

## Open

- **Is a cut byte-identical across hosts?** It is across directories on one machine. Nothing
  has compared a Linux cut with a macOS cut of the same commit. `prismio seed verify` on Linux
  answers it; it says so when the pin's `host` differs. CI does not run it yet (it needs a
  full clone, `fetch-depth: 0`).
- **The compiler should not record absolute library paths at all.** The cut rewrites them;
  a program built by an installed toolchain still carries the toolchain's path.
- **Comments in `runtime/*.c`** still name `bootstrap/seed.ll` and `tools/refresh_seed.py`.

## What the maintainer sets up

As of 2026-12-02 neither store exists: `bootstrap.prismio.org` does not resolve, and
`prismio-lang/prismio-bootstrap` is not a repository.

### 1. Cloudflare R2 (primary store)

1. **Dashboard → R2 → Create bucket:** `prismio-bootstrap`, with automatic location.
2. **Bucket → Settings → Public access → Custom domains → Connect domain:**
   `bootstrap.prismio.org`. The `prismio.org` zone must be on Cloudflare DNS.
3. **Bucket → Settings → Bucket lock rules → Add rule:** prefix `seed/`, retention
   *indefinite*.
4. **R2 → Manage API tokens → Create API token:** permission *Object Read & Write*, scoped
   to `prismio-bootstrap` only. Keep the *Access Key ID*, the *Secret Access Key* and the
   *Account ID*.
5. **On the machine you publish from**, outside the repository:
   ```bash
   export PRISMIO_STAGE0_R2_ACCOUNT=<account id>
   export PRISMIO_STAGE0_R2_ACCESS_KEY=<access key id>
   export PRISMIO_STAGE0_R2_SECRET=<secret access key>
   ```
   Needed only for `prismio seed publish`. Bootstrapping never needs credentials.

### 2. GitHub mirror

```bash
gh repo create prismio-lang/prismio-bootstrap --public --add-readme --description "Bootstrap seeds for the Prismio compiler (content-addressed; see prismio/docs/STAGE0_PLAN.md)"
```

```bash
gh release create seeds --repo prismio-lang/prismio-bootstrap --title "Bootstrap seeds" --notes "Each asset is <sha256>.ll.xz, pinned by bootstrap/zstage.json in prismio-lang/prismio. Never delete an asset: old tags bootstrap from it."
```

To start with the GitHub mirror alone, remove the R2 URL from the pin's `mirrors`: the gate
wants every listed mirror to serve the seed.

### 3. Decisions only the maintainer makes

- **Names:** `bootstrap.prismio.org` and `prismio-lang/prismio-bootstrap`, or something else.
- **Publishing, pushing, starting CI** (`gh workflow run ci.yml --ref main`).
- **Migration step 5.**
