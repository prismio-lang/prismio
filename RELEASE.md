# Releasing Prismio

The order matters: nothing is tagged until all five platforms have agreed on the
exact commit that would be tagged. A tag cannot be corrected quietly.

Everything below is a project command from `build.ums`, run as `prismio <command>`
from the checkout. What is still open is [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md)
plus whichever step below has not yet gone green on all five platforms. Take the
numbers in the release notes from the candidate that is tagged, never from an earlier one.
Commands below use 0.3.0; substitute the version you are releasing.

| Command | What it is for |
|---|---|
| `prismio build` | builds the compiler this checkout runs (`.prismio/build/release/prismio`) |
| `prismio suite` | the test suite, for the fast loop |
| `prismio verify` | suite, source lists, externs, AIF differential |
| `prismio gate` | the pre-push gate: lint, then the release gate on a packaged candidate |
| `prismio release` | the archive and its checksum for this host |
| `prismio bench` | the cross-language benchmarks |

## 0 · The commit

The release candidate is `main`'s head at push time, so everything generated from
the tree is refreshed first, in the commit that gets tested, never after it. A refresh after the gate makes a new commit the gate has not seen.

```bash
prismio build && prismio build       # twice: the host must be a fixpoint of this src/
git status --short                   # only the intended files; no stray .prismio-* or build/
```

The seed is what a new machine builds the compiler from. Git holds only its pin,
`bootstrap/zstage.json` ([tools/stage0_store.py](tools/stage0_store.py)). The gate builds from it
(`seed`) and asks every mirror for it (`stage0_published`), so a commit is releasable only
while the pinned seed can still build `src/` and is published. A release needs no cut of its
own. When `src/` has started to use something the pin cannot build, cut and publish first,
and commit the new pin:

```bash
prismio bootstrap && prismio seed && prismio seed publish
```

```bash
git log --oneline -1     # the commit CI will run on
prismio gate             # must be green on it
```

A clean checkout of that commit, bootstrapped once, must emit byte-identical
compiler IR to the packaged candidate. The gate checks it, and it is what makes
the tag reproduce the candidate. Re-run the gate on the commit you are about to
tag. It takes minutes and is the only thing that makes the tag mean what the
release notes say.

## 1 · The local gate

```bash
prismio gate
```

It lints, packages the host the way a user installs it (a bare generation has no
`lib/runtime/*.bc`, so every program the suite builds would fail), puts the pinned
LLVM first on `PATH` (the system's `clang` and `llvm-nm` cannot read LLVM 23
bitcode), and runs the release gate: the two-generation byte-identical fixpoint,
the candidate reproducing, the pinned seed and its mirrors, the suite, the AIF differential,
the corpus built and run, the `--verify` sweep, the JIT, the cross target, and
packaging with toolchain separation. Every check must be green.

Record the run in the release commit's message; it carries its own evidence.
`prismio verify` is the cheaper subset for the fast loop. Both are profiles of the
test engine (`tools/testkit/profiles.py`), and neither takes anything from its result
cache. `prismio suite release` adds the checks only some machines can run (the
Linux sanitizer smoke, the benchmark smoke, the documentation examples of
`../website`) and reminds you of the CI matrix.

## 2 · The five-platform matrix (needs the owner's go-ahead)

CI does not run on push: it is started by hand on the commit being judged.
Once that commit is pushed, run it with `gh workflow run ci.yml --ref main` (or the
Actions tab's Run workflow) and find the run with `gh run list --workflow ci.yml`.
It does source lists, a three-generation bootstrap from the pinned
seed, the fixpoint, the suite, the AIF differential, the seed neutrality check, packaging,
`verify_separation`, and a clean-environment smoke test of the packaged toolchain
outside the checkout. It runs on five runners, one per release archive: `windows-latest` (x64),
`windows-11-arm`, `ubuntu-latest` (x64), `ubuntu-24.04-arm` and `macos-latest` (arm64). The Linux
sanitizer and benchmark smokes run on x64 Linux only.

```bash
git push origin main                       # needs the owner's go-ahead
gh workflow run ci.yml --ref main          # nothing runs until this
gh run watch --exit-status                 # pick the new run; wait for all five
```

Do not go past this step until all five jobs are green on the exact commit you
pushed. If one is red, fix, re-run `prismio gate`, and push again; the commit
changes, so the earlier runs prove nothing about it.

## 3 · Artifacts and checksums

The five-platform CI run in step 2 also builds the archives. Each job ends with `release.py` on its
own runner and uploads the result, and when all five jobs are green a final `bundle` job merges them
into one artifact, `prismio-release`: the five `prismio-<version>-<os>-<arch>` archives
(`macos-arm64`, `linux-x64`, `linux-arm64`, `windows-x64`, `windows-arm64`) and their five `.sha256`
files. These are the exact bytes CI tested. Download them from the green run:

```bash
gh run download <run-id> -n prismio-release -D dist/release
ls dist/release            # five archives, five .sha256 files
```

The bundle job refuses to upload anything unless it finds exactly five checksums, so a partial set is
never offered as a release.

To build an archive on a machine yourself, from a checkout of the gate-green commit (for a platform
CI does not cover, or to check one by hand):

```bash
prismio build
prismio release
```

`prismio release` has the project host run `build --release`, checks the result is
a fixpoint, packages it with runtime bitcode and `std` rebuilt from source, runs
the separation checks, and writes `dist/release/prismio-<version>-<os>-<arch>`:
`.tar.gz` on macOS and Linux, `.zip` on Windows, with a `.sha256` beside it. The
`.sha256` files from different machines concatenate into one manifest, which is how several machines
produce one checksum file without any trusting the others. To ship an already
gate-green compiler instead of rebuilding, pass its binary (a bare
generation is fine; `release.py` packages it): `prismio release --compiler <binary>`.

The release step reads the oldest system the artifact runs on off the binaries,
because nothing else would notice. A macOS archive must say `minos 14.0` for the
compiler (the LLVM it links) and `11.0` for the programs it builds. The 0.1.0
candidate said `minos 27.0`, the build machine's version, and would not start on
macOS 26. A Windows archive must not import the Visual C++ runtime. Linux has no
such check: glibc binds every symbol to the build machine's version, so build the
Linux artifact on the oldest distribution you mean to support and copy the glibc
version it prints into the release notes.

`POST_INSTALL.txt` is read by nothing in this repository: the Windows `.exe`
installer, which lives elsewhere, displays it after a successful install. Do not
remove it because a grep finds no user.

Signing: artifacts are not signed and the release notes do not claim they are.
The checksum is the integrity story. If signing is added it belongs in
`tools/release.py` beside the checksum, not in a manual step.

## 4 · Clean-environment smoke test

Unpack somewhere other than the checkout, which would otherwise supply
whatever the package forgot, and build a program the checkout does not contain:

```bash
tar -xzf prismio-0.3.0-macos-arm64.tar.gz       # Windows: unzip the .zip
cd /tmp/clean && ./prismio-0.3.0-macos-arm64/bin/prismio --version
./prismio-0.3.0-macos-arm64/bin/prismio build smoke.psm -o smoke && ./smoke
```

The installer has its own check, because `curl ... | sh` is how most people arrive: from
the unpacked archive's directory, `PRISMIO_INSTALL=$(mktemp -d)/p PRISMIO_NO_MODIFY_PATH=1
PRISMIO_TARBALL=<archive> sh install.sh` must verify the `.sha256`, report the version, and
leave a compiler that builds `smoke.psm`. After the tag, `curl -fsSL https://prismio.org/install.sh | sh`
must do the same from the published release (the site's copy is
`../website/apps/web/public/install.sh`; keep it identical to the root `install.sh`).

`smoke.psm` is the program inlined in `.github/workflows/ci.yml`. It exercises
`sort`, an annotated `Map<Int, Int>` and a `Channel<T>` round trip, and prints
`18`. The annotated generic is the shape that once did not link.

## 5 · Tag and publish (needs explicit go-ahead)

Only after steps 2 to 4 are green on all five platforms:

```bash
git tag -a v0.3.0 -m "Prismio 0.3.0"        # on main's head, gate-green
git push origin v0.3.0

# The notes are the docs site's page, `../website/apps/docs/content/releases/0.3.0.md`.
# gh wants the body without the page's front matter:
awk '/^---$/ && n < 2 { n++; next } n >= 2' \
    ../website/apps/docs/content/releases/0.3.0.md > dist/release/NOTES.md

gh release create v0.3.0 \
    --title "Prismio 0.3.0" \
    --notes-file dist/release/NOTES.md \
    dist/release/prismio-0.3.0-*.tar.gz dist/release/prismio-0.3.0-*.zip \
    dist/release/prismio-0.3.0-*.sha256
```

A seed cut after the tag is optional. A tag builds from whatever its `zstage.json` pins,
which the gate has proved. Cut one (`prismio bootstrap && prismio seed && prismio seed publish`,
then commit the pin) only if the next cycle will use the tag's features.

Then publish the docs site from `../website`, at the commit whose
`verify-doc-examples.mjs` passed in both apps against this toolchain. Its
release-notes page is the one the GitHub release was created from, so the two
cannot differ.
