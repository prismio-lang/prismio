# Stage0: the seed out of git

Status: designed 2026-12-02, not built. Maintainer setup: below, "What the maintainer sets up". Next session: "Continuation prompt" at the end.

## Why

`bootstrap/seed.ll` is 39 MB of IR committed in git. 72 versions of it are 62.7 MB of the
repository's 94.8 MB pack: two thirds of every clone is old seeds, and each refresh adds
another 4–5 MB that never goes away. Keeping it out of the history is why the pre-commit
hook, `PRISMIO_ALLOW_SEED_COMMIT` and the "maintainer commits the seed" rule exist.

The build already depends on a download: `tools/setup_llvm.py` fetches 0.9–1.9 GB of pinned
LLVM by URL and SHA-256 before anything compiles. A 3 MB seed fetched the same way loses
nothing a clone can do today.

## What does not change

- **The seed itself.** It is the same target-neutral IR `tools/refresh_seed.py` writes now,
  cut from a fixpoint compiler, with no `target` lines and the `rt_seed_*` indirections.
- **The bootstrap.** gen0 from the seed, gen1 and gen2 from `src/`, fixpoint.
- **The rule.** "The committed seed must parse `src/`" becomes "the pinned stage0 must build
  `src/`". New syntax still lands as *teach, cut a stage0, then use it in `src/`*.
- **The runtime contract.** gen0 links this tree's `runtime/*.c`, so a runtime function the
  pinned seed calls keeps its name and arity until the pin moves past it (the comments in
  `llvm-api-backend.c` that say "the pinned seed calls it" stay true).

## What changes

The bytes move to a content-addressed store. Git keeps only their hash, in
`bootstrap/stage0.json`:

```json
{
  "seed": "sha256:9f3c8a…e41a",
  "size": 2879700,
  "built_from": "d6fe183",
  "cut": "2026-12-02",
  "mirrors": [
    "https://bootstrap.prismio.org/seed/",
    "https://github.com/prismio-lang/prismio-bootstrap/releases/download/seeds/"
  ]
}
```

- **The file name is the hash.** The file is fetched as `<mirror><hex>.ll.xz`, and the
  download is accepted only if its SHA-256 is that hex. Any mirror is as trustworthy as any
  other, and a dead one costs only a retry.
- **xz, not zstd.** Python's `lzma` is in the standard library of the 3.9 the tools run on;
  `zstd` is not before 3.14. xz is also smaller here: 2.88 MB against 3.05 MB for zstd -19.
- **`built_from`** is the commit the seed was cut from, a clean tree. Anyone can check it
  out, cut again and compare hashes (`prismio seed verify`).
- **The cache is per user:** `~/.cache/prismio/stage0/<hex>.ll` (`PRISMIO_CACHE_DIR`
  overrides; `%LOCALAPPDATA%\prismio\stage0` on Windows). Every checkout and worktree shares
  it, and it is only ever written after a hash check.

### The store

1. **Primary: a public Cloudflare R2 bucket** behind `bootstrap.prismio.org`. Downloads
   from R2 are free, the domain is ours, so the store can move without breaking an old tag,
   and an R2 bucket-lock rule makes `seed/` objects undeletable. Nothing is ever overwritten,
   because a new snapshot has a new name.
2. **Mirror: one release, `seeds`, in a separate `prismio-bootstrap` repository.** Every
   snapshot is an asset of that one release, so the main repository's Releases page shows
   only real versions. `gh`, already authenticated on the maintainer's machine, uploads it.

A snapshot is the seed only, with no binaries. Release binaries stay where they are.

## The commands

Everything is a `build.ums` command, and `prismio seed` takes a subcommand as its first
argument, the way `prismio suite` takes a profile.

| Command | What it does |
|---|---|
| `prismio bootstrap` | Fetches the pinned seed (or uses the cache), then gen0 → gen1 → gen2. `--promote`, `--keep` as now. |
| `prismio seed` | Cuts a seed from `build/gen2`, checks that it bootstraps, compresses it, writes `stage0.json`. Publishes nothing. |
| `prismio seed publish` | Uploads the pinned seed to every mirror, then reads it back from each and checks the hash. |
| `prismio seed status` | Shows the pin, whether it is cached, and whether each mirror serves it. |
| `prismio seed verify` | Checks out `built_from` in a temporary worktree, cuts there, and compares with the pin. |
| `prismio seed fetch` | Downloads the pin into the cache only (for CI caches, or going offline). |

```
commands {
    // gen0 from the pinned stage0 (bootstrap/stage0.json, fetched and hash-checked, cached per
    // user), then gen1 and gen2 from src/. `--seed <file.ll>` starts from a local seed instead.
    command("bootstrap") {
        description = "Build the compiler from the pinned stage0: gen0 from the seed, then gen1 and gen2"
        run("tools/bootstrap.py", "--seed", "--out", "build/gen0")
        run("tools/bootstrap.py", "--compiler", "build/gen0", "--out", "build/gen1")
        run("tools/bootstrap.py", "--compiler", "build/gen1", "--out", "build/gen2", args)
    }

    // A stage0 is a seed: cut, publish, inspect. `prismio seed` alone cuts from build/gen2
    // and repins bootstrap/stage0.json; `publish` uploads the pin; `status`, `verify`, `fetch`.
    command("seed") {
        description = "Cut, publish or inspect the pinned stage0: prismio seed [cut|publish|status|verify|fetch]"
        run("tools/stage0.py", "--compiler", "build/gen2", args)
    }
}
```

### Rules the tools enforce

- **`prismio seed` (cut) refuses a dirty tree** under `src/`, `std/`, `runtime/` or
  `build.ums`, the inputs the seed is built from, so `built_from` names exactly what was
  cut. It also refuses a `build/gen2` that is older than `HEAD`, and says to run
  `prismio bootstrap` first.
- **The pin and the bytes are never apart for long.** Cutting writes the `.ll.xz` to the cache
  and `stage0.json` together, and its last line is the next step:
  `publish with: prismio seed publish`.
- **The gate refuses an unpublished pin.** A new gate check, `stage0_published`, asks every
  mirror for the pinned hash, so a `stage0.json` that only exists on one laptop cannot be
  pushed. The existing `seed` check then bootstraps from the pin, as it does from the
  committed file today.
- **Publishing needs credentials only for R2:** `PRISMIO_STAGE0_R2_ACCESS_KEY` /
  `_SECRET` / `_ACCOUNT`, signed with SigV4 in standard-library Python (no boto3). The
  GitHub mirror uses `gh release upload`. A mirror whose credentials are missing is skipped
  and named, and `publish` fails if no mirror ends up serving the file.

## The workflow

When `src/` wants something the pinned stage0 does not understand:

```
1. teach the frontend                    commit A  (src/ does not use it yet)
2. prismio bootstrap                     build/gen2 from A
3. prismio seed                          cut, check, repin stage0.json
4. prismio seed publish                  R2 + GitHub mirror, read back
5. git commit bootstrap/stage0.json      commit B  (a 4-line diff)
6. use the feature in src/               commit C, any time later
```

- **Teaching needs no snapshot.** Several features can be taught and covered by one cut.
- **Removing syntax needs no snapshot.** For a breaking change: teach the new form beside
  the old and cut; migrate `src/`; then delete the old form. The pinned stage0 accepts both,
  and `src/` uses neither of the removed things.
- **A release needs no snapshot of its own.** A tag builds from whatever its `stage0.json`
  pins. `RELEASE.md` step 5 ("cut the release's seed after the tag") becomes optional:
  cut one only if the next cycle will use the tag's features.

## The code

| File | Change |
|---|---|
| `tools/stage0.py` | New: `cut`, `publish`, `status`, `verify`, `fetch`. `cut` reuses `refresh_seed.py`'s body (moved here). |
| `tools/stage0_store.py` | New: resolve → download → hash → cache, mirror fallback, R2 SigV4 PUT, `gh` upload. Shares `download()` with `setup_llvm.py` (moved to a small module both import). |
| `tools/bootstrap.py` | Bare `--seed` resolves through `stage0_store`; `--seed <path>` takes `.ll` or `.ll.xz`. |
| `tools/refresh_seed.py` | Deleted once `stage0.py cut` replaces it. |
| `tools/testkit/checks.py` | `seed` reads the pin, plus the new `stage0_published` check (`network` resource, `cache=never`). |
| `.github/workflows/ci.yml` | `actions/cache` on the stage0 cache keyed by `hashFiles('bootstrap/stage0.json')`; the neutrality grep runs on the fetched seed. |
| `.githooks/pre-commit` | The seed clause and `PRISMIO_ALLOW_SEED_COMMIT` go. It refuses `bootstrap/*.ll` instead, so a cut is never committed as a file by accident. |
| `build.ums` | The two commands above. |
| `tools/setup.py` | `next_steps()` says `prismio bootstrap`; `--check` reports whether the pin is cached. |

## Migration

1. **Pin the seed already in the tree first,** so nothing changes underneath anyone:
   compress `bootstrap/seed.ll` as it is, publish it, and write `stage0.json` with
   `built_from: d6fe183`. Then `prismio bootstrap` from the pin and from the file must give
   the same gen2 IR.
2. Land the tools, the gate check, the CI cache and the commands, while `seed.ll` is still
   present.
3. **Delete `bootstrap/seed.ll`** in its own commit. After that, the repository stops growing
   by a seed per refresh.
4. **Update the documentation in the same change:** CLAUDE.md (the seed section and the
   two load-bearing rules), `RELEASE.md` §1 and §5, `README.md`, and the developer docs in
   `../website/apps/developers/content`: `compiler/bootstrap.md`,
   `start/development-setup.md`, `start/repository-tour.md`,
   `cookbook/add-a-language-feature.md`, `testing/fixed-point-verification.md`,
   `glossary.md`, `faq.md`.
5. **Optional, and the maintainer's call:** remove the 62.7 MB already in history with
   `git filter-repo --path bootstrap/seed.ll --path bootstrap/prismio-seed.ll --invert-paths`.
   This rewrites every commit and both release tags, and needs a force push.

## Decided against

- **Compressed seed still in git** (Zig's `zig1.wasm`): growth drops about 10×, but the hook
  and the commit ceremony stay.
- **One GitHub release per snapshot in this repository:** clutters Releases with
  non-versions.
- **An orphan `seeds` branch:** `git clone` fetches every branch, so the bloat returns.
- **Git LFS:** every contributor installs it, and CI downloads count against LFS bandwidth.
- **GHCR / OCI artifacts:** works, but needs `oras` or the registry's token handshake for a
  plain download.
- **Prebuilt binaries as the snapshot:** about 30 MB × 5 platforms per cut, and a new
  platform still needs the IR. Binaries stay a release thing.
- **`cfg(bootstrap)`-style dual code in `src/`** (Rust's way of pinning only releases): needs
  conditional compilation and two copies of every such spot. Snapshots are cheaper.

## Open

- Is the cut byte-identical across hosts? `refresh_seed.py` strips CRs and the target
  lines, but nothing has yet compared a seed cut on Linux with one cut on macOS from the same
  commit. `prismio seed verify` in CI on Linux answers this. Until it does, `verify` compares
  with a cut on the same OS that made the pin, and says so.
- The store is set up by hand in the maintainer's accounts: see the next section.

## What the maintainer sets up

None of this blocks the code: the tools can be built and tested against a local mirror
(`file://` or a localhost server). Only migration step 1, publishing the first real pin,
waits for 1 and 2.

### 1. Cloudflare R2 (primary store)

1. **Dashboard → R2 → Create bucket:** `prismio-bootstrap`, with automatic location.
2. **Bucket → Settings → Public access → Custom domains → Connect domain:**
   `bootstrap.prismio.org`. The `prismio.org` zone must be on Cloudflare DNS. If it is not,
   say so: the plan then uses another domain, because the `r2.dev` URL is rate-limited and not
   meant for this.
3. **Bucket → Settings → Bucket lock rules → Add rule:** prefix `seed/`, retention
   *indefinite*. Then nothing, including a leaked token, can delete or overwrite a published
   seed, and every old tag keeps bootstrapping.
4. **R2 → Manage API tokens → Create API token:** permission *Object Read & Write*, scoped
   to `prismio-bootstrap` only, with no expiry or a long one. Keep the *Access Key ID*, the
   *Secret Access Key* and the *Account ID*.
5. **On the machine you publish from**, outside the repository (for example in
   `~/.zshenv`, or loaded from your password manager):
   ```bash
   export PRISMIO_STAGE0_R2_ACCOUNT=<account id>
   export PRISMIO_STAGE0_R2_ACCESS_KEY=<access key id>
   export PRISMIO_STAGE0_R2_SECRET=<secret access key>
   ```
   These are needed only for `prismio seed publish`. Bootstrapping never needs credentials.

### 2. GitHub mirror

```bash
gh repo create prismio-lang/prismio-bootstrap --public --add-readme --description "Bootstrap seeds for the Prismio compiler (content-addressed; see prismio/docs/STAGE0_PLAN.md)"
```

```bash
gh release create seeds --repo prismio-lang/prismio-bootstrap --title "Bootstrap seeds" --notes "Each asset is <sha256>.ll.xz, pinned by bootstrap/stage0.json in prismio-lang/prismio. Never delete an asset: old tags bootstrap from it."
```

`gh` already being signed in as an account that can write to `prismio-lang` is all
`publish` needs for this mirror.

### 3. Decisions only the maintainer makes

- **Names:** `bootstrap.prismio.org` and `prismio-lang/prismio-bootstrap`, or something else.
- **Commits:** each step of the migration is committed on your word, as usual.
- **Migration step 3** (deleting `bootstrap/seed.ll`) happens once `prismio bootstrap` from
  the pin is green on all three CI platforms. Starting the CI run is yours:
  `gh workflow run ci.yml --ref main`.
- **Migration step 5** (rewriting history to drop the old seeds) happens only if you ask. It
  rewrites `v0.1.0` and `v0.2.0` and needs a force push.

## Continuation prompt

Paste this to start the next session:

> Build the stage0 plan in `docs/STAGE0_PLAN.md`: the bootstrap seed moves out of git into
> a content-addressed store pinned by `bootstrap/stage0.json`. Read the whole plan and the
> "Stage0" section of CLAUDE.md first; the plan is the spec, so if the code disagrees with
> it, say so before changing course.
>
> Order:
> 1. `tools/stage0_store.py`: resolve → download → SHA-256 → per-user cache, mirror fallback,
>    `.ll.xz` via `lzma`. Move `download()` out of `tools/setup_llvm.py` into a shared module
>    rather than copying it. Python 3.9: no `zstd`, no 3.10+ syntax.
> 2. `tools/stage0.py` with `cut` (take over `refresh_seed.py`'s body, add the dirty-tree and
>    stale-gen2 refusals), `publish` (R2 PUT with stdlib SigV4 plus `gh release upload`,
>    then download each back and check), `status`, `verify` and `fetch`.
> 3. `tools/bootstrap.py`: bare `--seed` resolves the pin; `--seed <path>` takes `.ll` or
>    `.ll.xz`.
> 4. `build.ums`: the `bootstrap` and `seed` commands exactly as the plan shows them.
> 5. Testkit: the `seed` check reads the pin; add `stage0_published`. Add a harness test in
>    `tests/harness/` that runs fetch/cut/verify against a local mirror under `scratch()`
>    (declare `reads`, pass `prismio suite full --audit`).
> 6. CI cache, the pre-commit hook change, and `tools/setup.py`'s next steps.
> 7. Migration step 1: if the R2 bucket and the GitHub mirror exist (`prismio seed status`
>    tells you), compress and publish the current `bootstrap/seed.ll` unchanged as the first
>    pin, with `built_from: d6fe183`, and prove that gen2 IR from the pin equals gen2 IR
>    from the file. If they don't exist yet, stop and list what is missing from the plan's
>    "What the maintainer sets up".
> 8. Docs: CLAUDE.md, `RELEASE.md`, `README.md` and the developer pages the plan lists in
>    `../website/apps/developers/content`.
>
> Do not delete `bootstrap/seed.ll` and do not rewrite history; both wait for my word. Work on
> `main` with no worktree. Leave alone the uncommitted work already in the tree (closure
> parameter inference in `src/parse`, `src/sema` and `tests/`, plus `sandbox/`, `benchmarks/results/`
> and the other `docs/*_PLAN.md` files). Never run `prismio build` or edit `src/`, `std/` or
> `runtime/` while a suite runs. Run `prismio suite smoke` after each step and
> `prismio suite full` before proposing a commit, and say which ran. Commit only when I say
> so, naming paths.
