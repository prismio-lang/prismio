# Dependencies and registry plan

**Registry and Git fetching are planned for v0.5.0.** v0.4.0 delivers library targets, local
project paths, direct `.plib` files, and dependency placement in `lib/` and `lib/shared/`.
[UMS_PLAN.md §5.1–5.2](UMS_PLAN.md#51-local-libraries-and-dependencies) defines that local build
pipeline. Registry sources enter it after download and verification.

How a project names packages, how they are resolved, fetched, cached and compiled, and the
registry that serves them: `registry.prismio.org` (API, a Cloudflare Worker), `cdn.prismio.org`
(R2 behind Cloudflare's cache), Supabase (Postgres and Auth), and `packages.prismio.org` (the
static site). Depends on `docs/UMS_PLAN.md` §5 (local dependencies, v0.4.0) and §6 (string keys,
`as`, v0.5.0).

Decided 2026-11-30 with the maintainer. *Assumed* marks a default this plan builds that was not
asked.

## 0. Where things stand

**Compiler side.** `implementation(...)`, `api(...)` and `testImplementation(...)` in a
`dependencies` block (`ums/model/lowering.psm:667`). Path dependencies resolve and are written to
`prismio.lock`, but their sources are **not** added to import search or linked. Registry
dependencies fail at the fetch (`ums/dependency/resolve.psm`). There is no global cache.

**Registry side** (`../website/apps/packages-api/src/index.ts`, `apps/packages`). A Worker with
`/v1/upload-url` and `/v1/download`, a static site with Supabase sign-in (Google, GitHub, email
one-time code), and no database tables. The Worker is replaced, not extended, because:

1. **Anyone signed in can publish under any name.** There is no ownership: the only check is
   whether an R2 object exists.
2. **The upload URL can overwrite.** A presigned PUT is valid for 300 s and is not tied to a hash,
   so the archive can be replaced with different bytes after the check. Two people asking at once
   both get a URL; the last write wins.
3. **Nothing is recorded:** no hash, no publisher (except R2 object metadata), no state.
4. **The archive is never opened**, so the registry cannot know what it serves.
5. **Deleting an object makes the version publishable again**, which is exactly the silent
   replacement the maintainer wants impossible.
6. **Every publish lists the whole bucket** to compute usage: one billed list per 1,000 objects,
   per publish.
7. R2 S3 keys live in the Worker; an R2 *binding* needs no keys at all.

The site's sample data (`apps/packages/lib/packages.ts`) names official packages `@prismio/…`,
which §1.1 forbids; it becomes unscoped names.

## 1. Names

### 1.1 Who may use which name

- **Official packages are unscoped:** `json`, `net-http`. Only the Prismio team publishes them
  (an internal flag on the account, not an org anyone can join).
- **Everyone else publishes under an org:** `@flux/charts`. An unscoped name from a non-official
  account is refused at publish.
- **Orgs are first come, first served.** Each user may create up to 10.
- **An org name may not contain "prismio"**, checked on a normalised form: lowercased, `-`
  removed, then lookalikes mapped (`0→o 1→i l→i 3→e 4→a 5→s 7→t 9→g`), so `@pr1sm-io` is refused
  too. Also reserved: `std`, `core`, `ums`, `build`, `test`, `admin`, `api`, `www`, `registry`,
  `packages`, `cdn`, `docs`, `security`, `support`, `official`, `root`, `null`.
- **A new org whose normalised form equals an existing org's is refused** (`@f1ux` when `@flux`
  exists), because users type org names from memory.

### 1.2 Syntax

| | Rule | Why |
|---|---|---|
| Org | `[a-z][a-z0-9-]{1,38}`, no `--`, no trailing `-` | GitHub's org length, so a GitHub org name always fits |
| Package | `[a-z][a-z0-9-]{0,63}`, same `-` rules | Fits a path component everywhere |
| Within one org (or the official set) | `foo-bar` refused when `foobar` exists, and the reverse: names are compared with `-` removed | Near-identical names are how a typo picks the wrong package |

Names are ASCII only. That removes the whole Unicode-confusable problem instead of managing it.

### 1.3 Import name

`@flux/charts` is imported as **`import charts`**: the package part, with `-` replaced by `_`
(`@flux/net-http` → `import net_http`), since a module name is an identifier.

- **Clashes are errors** (`UMS2901`), never resolved by order: two dependencies with the same
  import name, a dependency named like a top-level module or directory of the project, or one
  named `std`, `ums` or `build` (`import build` is the manifest's own module). The error names both
  and gives the fix:

  ```
  error[UMS2901]: "@a/charts" and "@b/charts" are both imported as `charts`
    --> build.ums:14:5
     = help: rename one: "@b/charts" = "1.0.0" as bcharts
  ```

- `as <name>` gives a dependency a different import name (UMS_PLAN §6). The alias must itself be
  an identifier and is subject to the same clash rule.
- For comparison: Cargo has no orgs, so two different crates never share a name. A clash only
  happens with the same crate from two sources, and the fix is a rename key,
  `bcharts = { package = "charts", version = "1.0" }`. `as` is the same idea.

## 2. The manifest

### 2.1 Three blocks

```ums
dependencies {
    // Production: what the program's own sources import.
    "@flux/charts" = "1.2.0"
    "@flux/parser" = path("../parser")
    "@flux/llvm" = git("https://github.com/flux/llvm-bindings", ref = "v1.2.0")
    json = "2.0.1"
}

devDependencies {
    // Development and tests: test(...) targets only.
    "@flux/testkit" = "0.3.0"
}

buildDependencies {
    // .psm tools that commands and after steps run.
    "@flux/codegen" = "1.0.0"
}
```

- Keys: a string for an org package, or a bare identifier for an official one (`json = ...`).
- One entry per package per block (`UMS2902`). A package in two blocks is allowed (a production
  dependency is also available to tests, so listing it again in `devDependencies` is a warning:
  `UMS2903`).
- **What each block can be imported from** is checked by import resolution:
  `dependencies`: every target. `devDependencies`: `test(...)` targets only; an `executable`
  importing one is `UMS2904`. `buildDependencies`: only `.psm` started by a `run(...)` step in
  `commands` or `after`.
- **Not transitive:** a dependency's own `devDependencies` and `buildDependencies` are never
  fetched.
- The old `api` scope has no replacement (*assumed*: re-exporting a dependency's API is a language
  question for later, not a manifest one).

### 2.2 Version: exact only

`"1.2.0"` means exactly 1.2.0. There are no ranges (`^`, `~`, `>=`, `*`): `UMS2905` with "write
the exact version". Semantic Versioning 2.0 syntax with optional pre-release (`1.0.0-beta.2`).
Build metadata (`1.0.0+abc`) is refused, because SemVer ignores it for ordering, so `+a` and `+b`
would be different archives with no order between them.

### 2.3 `path("dir")` and `path("file.plib")`

These local inputs are planned for v0.4.0 (UMS_PLAN §5.1). Paths are relative to the declaring
`build.ums`. A directory declares a library target in its own `build.ums`. A file carries a
portable, compatible package `.plib`. The project or artifact package name must match the key
(`UMS2906`). The lock records the relative path and content identity. The 0.5.0 grammar allows
scoped keys and aliases for those inputs as well.

### 2.4 `git(url, ref = "...")`

- `ref` is a tag, branch or commit (only `ref` for now). The lockfile records the **commit** it
  resolved to; a branch moves only on `prismio update`.
- URLs: `https://` and `ssh://` / `git@host:path` (a git dependency may be a private repository
  even though the registry is public). `http://`, `file://`, `ext::` and every other transport are
  refused (`UMS2907`). The `ext::` transport runs commands, and `http` can be modified in transit.
- Git runs with `-c protocol.allow=never -c protocol.https.allow=always -c
  protocol.ssh.allow=always -c core.hooksPath=<empty dir> -c core.fsmonitor=false`,
  `GIT_TERMINAL_PROMPT=0` and no submodules, so a cloned repository can run nothing. `git` must be
  on `PATH` (`UMS2908` otherwise).
- The checkout's content hash (SHA-256 of the files' sorted paths and bytes) is locked beside the
  commit, so a rewritten tag or a forced push is caught even when the commit ID was reused.

### 2.5 Published packages

`prismio publish` refuses `path(...)` (directories and `.plib` files) and `git(...)` in
`dependencies` and `buildDependencies`
(`UMS2909`): a registry package must build from the registry alone. Those entries in
`devDependencies` are dropped from the published manifest (they only ran the author's own tests),
and the command says which ones it dropped.

### 2.6 Migration

`implementation("x", "1.2.0")` → `dependencies { x = "1.2.0" }`, `implementation("x", "1.2.0",
"../x")` → `x = path("../x")`, `testImplementation` → `devDependencies`, `api` → `dependencies`
with a warning. The old forms warn for one release (`UMS2910`); `prismio fmt --fix` rewrites them
(UMS_PLAN §3.4).

## 3. Resolution

### 3.1 The graph

Exact versions make the graph a lookup, not a search: every edge names one version. Resolution
reads the root's blocks, then each dependency's `dependencies` (only), recursively, with the
lockfile's entries used where present.

- **Cycles** (`@a/x` → `@a/y` → `@a/x`) are `UMS2911`, naming the cycle.
- **Depth** over 64 is `UMS2912` (a guard, not a design limit).

### 3.2 Two versions of one package: both are built

Decided: when the graph has `@x/lib 1.2.0` and `@x/lib 1.3.0`, both are compiled.

- **Each `(package, version)` is its own module tree.** Symbols are mangled with the package and
  version, so the two never collide. Each package imports the version *it* declared.
- **Their types are different types.** A `Point` from 1.2.0 passed where 1.3.0's `Point` is
  expected is a type error, and the message must name both versions and say why:
  `expected @x/lib 1.3.0 Point, found @x/lib 1.2.0 Point (two versions of @x/lib are in this
  build: @a/app needs 1.2.0, @b/ui needs 1.3.0)`.
- **Globals are separate.** A module-level `let` is a global, so each version has its own.
  Documented.
- **Native code allows one version.** A package with a `native { }` block may appear in only one
  version (`UMS2913`), because its C symbols cannot be renamed safely. Cargo has the same rule
  (`links`).
- `prismio tree` prints the graph and marks every duplicated package, so a user can see why.

### 3.3 Folding the duplicates

1. **Frontend:** a module whose source bytes and resolved imports are identical in both versions
   is compiled once and shared. Cache key = source hash + imports' keys.
2. **Backend:** the program is closed and internalized, so LLVM's `MergeFunctions` pass at -O2 and
   above folds functions that are identical after codegen, even with different names. A function
   whose address is taken keeps a distinct address through a thunk, so `fn` values compare as
   before.
3. Measured on a fixture with two versions that share 90% of their code, before it lands.

### 3.4 Lockfile v2 (`prismio.lock`)

Beside `build.ums`, committed. The v0.4.0 format records local paths and prebuilt artifacts.
v0.5.0 adds the registry, Git, and toolchain fields below. One entry per graph node:

```
version = 2

[[package]]
name = "@flux/charts"
version = "1.2.0"
source = "registry"
sha256 = "9f2c…"
dependencies = ["@flux/core 2.0.0", "json 2.0.1"]

[[package]]
name = "@flux/llvm"
version = "1.2.0"
source = "git+https://github.com/flux/llvm-bindings"
ref = "v1.2.0"
commit = "4b1e…"
sha256 = "c07a…"
```

- **The SHA-256 of a downloaded registry or Git input is checked on every build**, from cache or
  network. A mismatch is `UMS2914` and is never bypassed by a flag. Local inputs are editable:
  changed bytes trigger a rebuild and refresh the local lock entry. In v0.5.0, `--locked` refuses
  that update.
- `--locked`: fail if the manifest needs a change to the lockfile (for CI). `--offline`: no
  network; everything must be in the cache.
- v0.4.0 rewrites a v1 lockfile as v2 on the next resolve, with a note.

## 4. Fetch, cache and build

### 4.1 Global cache

`PRISMIO_CACHE_DIR`, else `~/Library/Caches/prismio` (macOS), `$XDG_CACHE_HOME/prismio` or
`~/.cache/prismio` (Linux), `%LOCALAPPDATA%\prismio\cache` (Windows).

```
registry/index/<name>.json                 index files, revalidated by ETag
registry/archives/<name>/<version>.tar.gz  as downloaded, hash-checked
registry/src/<name>/<version>/             extracted, read-only
git/db/<sha256(url)>/                      bare clones
git/src/<sha256(url)>/<commit>/            checkouts
```

- **Atomic:** extract into `tmp/<random>/`, verify, write a `.ok` file holding the SHA-256, then
  rename into place. A directory without `.ok` is incomplete and is deleted and fetched again.
- **Concurrent builds** take an exclusive lock file per package directory, so two builds never
  extract into the same place.
- `prismio cache clean` empties it; nothing else ever deletes from it.

### 4.2 Extraction is defensive on the client too

The client checks every archive even though the registry already did (§6.3), because a cache or
a git checkout is not the registry. It refuses: absolute paths, `..`, symlinks, hard links,
devices, FIFOs; `\`, `:` or control characters in a name; Windows device names (`CON`, `NUL`,
`COM1`, …); two paths equal under case folding; paths over 200 characters or deeper than 16;
more than 5,000 files, a file over 10 MB, or over 50 MB in total (counted while decompressing, so a
gzip bomb stops at the limit, never after it).

### 4.3 Compiling a dependency

Before 1.0 almost every minor release breaks something, so one compiler cannot be assumed to
build every package. Decided: packages inside the project compiler's **compatible range** are
built by it, as `.plib`; a package outside it gets **its own compiler** and is linked as object
code.

#### 4.3.1 Compatible ranges

- Each compiler release states the oldest version whose packages it still builds unchanged:
  `compatibleFrom` (a constant in the compiler, `PRISMIO_COMPATIBLE_FROM`). A release with a
  breaking change sets it to itself, which starts a new range. Example: 0.5.0 through 0.9.x share
  `compatibleFrom = 0.5.0`; 0.10.0 breaks and sets `0.10.0`.
- A package's `project.prismio` is the version it was written for. The project compiler `c`
  builds it as part of the shared build when `compatibleFrom(c) ≤ prismio ≤ c`.
- The project itself must be in its own compiler's range (as today).
- Every release, with its range and per-platform archive hashes, is listed in
  `https://cdn.prismio.org/toolchains/index.json`, which `prismio release` and the release
  procedure (`RELEASE.md`) update.

#### 4.3.2 Shared build: the normal case

- Verify the registry source archive and extract it in a temporary work directory on a cache
  miss (§4.1–4.2). Read its `build.ums` and compile its library target through the v0.4.0 package
  build pipeline. The extracted source may be retained in the global cache for reuse.
- Materialize direct artifacts in the consuming project's root `lib/`. Reuse them for transitive
  references to the same node. Embed unique transitive components and put shared transitive
  components under `lib/shared/` (UMS_PLAN §5.2). The `lib/` layout is independent of how each
  source was fetched. Reuse compiled components by compiler identity, target triple, profile
  codegen settings and resolved inputs. The root's profile applies to every source build.
- Whole-program optimization sees across every package: inlining, internalizing, folding
  duplicates (§3.3).

#### 4.3.3 Isolated build: a package outside the range

A package older than `compatibleFrom(c)`, or newer than `c`, is built by the newest release in
*its* range, fetched into the global cache as `toolchains/<version>/` from the toolchain index,
with the SHA-256 checked. The lockfile records that version and hash. The build prints one warning
per isolated package, so it is never silent, and `prismio tree` marks them.

That compiler builds the package and **its own dependencies** (an "island", shared within itself)
into one object, which the project links. Objects from two compilers can be linked only under these
rules. Each one is required, because breaking it corrupts memory rather than failing to link:

1. **Only a C-ABI surface crosses the boundary.** The project may call the package's `export fn`s
   whose parameters and results are C types: integers, floats, `Bool`, pointers, `repr(C)` structs.
   `String`, `Vec`, `Map`, optionals, closures and enums cannot cross: their layout and the
   runtime that owns them differ between compilers. Calling anything else is `UMS2916`, naming the
   function, the type, and the fix ("use @x/lib ≥ 2.0.0, built for Prismio 0.10, or build this
   project with Prismio 0.6").
2. **Generic functions cannot be used**: they are instantiated in the caller, by the caller's
   compiler, from source it may not be able to compile.
3. **Memory never changes owner.** Each island has its own runtime and allocator. A block one
   runtime allocated and the other frees corrupts the slab allocator, the same rule as the
   `rt_base_alloc` seam. A pointer the package returns is released only by a function the package
   exports for that.
4. **The island's runtime is private.** Runtime symbols are global C names (`rt_base_alloc`, …).
   The island is linked into one relocatable object (`ld -r`), and every symbol except its exports
   is made local; exports are renamed with the package and version, so two islands never clash.
5. **The interface is plain `extern fn` declarations.** The island's compiler writes them, in the
   minimal syntax every compiler since 0.3 parses, and the project compiler reads them like a
   hand-written `extern` block.
6. **It costs size and speed:** a second runtime in the binary (counted by `binaryBudget`), no
   inlining or optimization across the boundary, separate globals.
7. **Cross-compiling** needs that compiler release to exist for the host and to support the target
   triple (`UMS2917` otherwise, naming both).

In practice this works for leaf libraries with a C-like API (compression, hashing, a parser that
returns integers and buffers) and fails clearly for a library whose API is Prismio types. That
failure is the fallback doing its job: upgrade the package, or the project.
- **Nothing in a dependency runs.** Its `commands`, `after` steps, `toolchain` and `profiles` are
  ignored (a note in `-v` output says so). Its `native { }` C is compiled, which runs no code of
  the package's. There are no build scripts, so `prismio build` never executes downloaded code.
- These modes depend on the import and merge pipeline planned for v0.4.0 (UMS_PLAN §5.2).

## 5. Registry architecture

```
prismio CLI ──HTTPS──> registry.prismio.org   Worker: auth, publish, state changes, rate limits
                            │ R2 binding           │ Supabase secret key (Worker secret only)
                            ▼                      ▼
                      R2 prismio-packages      Supabase Postgres + Auth
                            │
prismio CLI ──HTTPS──> cdn.prismio.org          index files and archives, edge-cached
browser ────HTTPS──> packages.prismio.org      static site; reads public views; writes go to the Worker
```

- **All writes go through the Worker.** The site and the CLI never write to Supabase directly, so
  one place checks permissions and writes the audit log. Tables have RLS on and no insert/update
  policy for `anon` or `authenticated`; the site reads public views through `SELECT` policies.
- **The Worker uses an R2 binding**, not S3 keys (removes `R2_ACCESS_KEY_ID`,
  `R2_SECRET_ACCESS_KEY`, `R2_ACCOUNT_ID`).
- **The Worker calls Postgres functions** (`SECURITY DEFINER`, fixed `search_path`) through
  PostgREST with the Supabase secret key, held only as a Worker secret. Each function checks its
  own preconditions inside one transaction, so a check and its write cannot race.
- **Session JWTs are verified in the Worker** against Supabase's JWKS (asymmetric signing keys),
  instead of a request to `/auth/v1/user` per call.

### 5.1 Plans this needs

- **Workers Paid** ($5/month). Opening and checking a 10 MB archive takes more CPU than the free
  plan's 10 ms per request.
- **Supabase Pro** ($25/month). Free projects pause after a week without activity, and there are
  no daily backups. A registry that pauses is not production-ready.
- R2 stays within the free tier for a long time: §8's 9 GiB stop stays.

## 6. Publishing

### 6.1 The archive `prismio publish` builds

A deterministic `.tar.gz`: files sorted, mtime 0, uid/gid 0, mode 0644 (0755 never: nothing in
a package is executable), no extended attributes. It contains `build.ums`, `prismio.lock` if any,
the files the targets reference, `README.md`, and the `LICENSE` file if one is named.
`.prismio/`, `.git/` and anything `.gitignore` ignores is left out. `--dry-run` builds it, lists
its files and size, and runs every server-side check locally.

Before uploading, the CLI builds the package from the extracted archive in a scratch directory
(`prismio publish` fails if it does not build), as Cargo does.

### 6.2 `POST /v1/publish`

Body: the archive. Headers: `Authorization`, `Prismio-Package`, `Prismio-Version`,
`Prismio-Sha256`, `Content-Length`. In order, stopping at the first failure:

1. **Kill switch and rate limits** (§8).
2. **Authenticate** the token (§7) and require the `publish` scope for this package.
3. **Size:** `Content-Length` ≤ 10 MB, then read at most that many bytes.
4. **Hash** the bytes; they must equal `Prismio-Sha256` (`400`).
5. **Open and check the archive** (§6.3). Its `build.ums` must parse, and its `project.name` and
   `project.version` must equal the headers.
6. **Reserve** in one transaction (`begin_publish`): the user may publish here (official account
   for an unscoped name, org member with `publisher` or `owner` role, or a trusted publisher token
   for this package); creating a new package also needs the `publish:new` scope and is subject to
   the new-package rate limit; **no row exists for this `(package, version)` in any state**,
   which is the rule that makes a deleted version unrepublishable; org and global storage quotas
   are not exceeded. Inserts the row as `uploading`. A unique constraint on `(package_id,
   version)` is the final arbiter if two requests race.
7. **Write to R2** at `packages/<name>/<version>.tar.gz` with `onlyIf` "does not exist" and the
   SHA-256 checksum, so R2 itself refuses an overwrite and a corrupted write.
8. **Commit** (`finish_publish`): state `live`, storage counter incremented, audit log row.
9. **Rewrite the index file** `index/<name>.json` from the database and purge it from the CDN
   cache.
10. **Notify** every org owner by email (§7.5).

If anything after step 6 fails, the row becomes `failed` and the object (if written) is deleted. A
failed attempt does **not** burn the version. A scheduled job (every 5 minutes, `pg_cron` calling
the Worker) reconciles `uploading` rows older than 15 minutes: object present with the right hash
→ finish; otherwise → `failed` and delete.

### 6.3 Archive checks (server)

Everything in §4.2, plus:

- gzip of a POSIX ustar or pax tar; nothing else.
- Every target's entry and every `native` source the manifest names is in the archive.
- No `toolchain` block (a host path means nothing in a package). `commands` and `after` are
  allowed, since they only run in the author's own checkout, but are listed on the package page.
- `README.md`, if present, ≤ 500 KB.
- Text in `description` ≤ 280 characters, ≤ 5 keywords of ≤ 20 characters.
- ≤ 100 entries across `dependencies` and `buildDependencies`, each naming a version that exists
  and is `live` or `paused` in this registry (`deleted` and `removed` are refused).

### 6.4 Trusted publishing from GitHub Actions

Both ways to publish from CI are supported: a stored token (`PRISMIO_REGISTRY_TOKEN`) or trusted
publishing with no stored secret.

- An owner adds a trusted publisher on the package's settings page: GitHub repository, workflow
  file name, optional environment. The database stores the repository's **numeric owner ID and
  repository ID**, not only its name, so a deleted and re-created repository with the same name
  cannot publish.
- The workflow requests an OIDC token with audience `registry.prismio.org` and sends it to
  `POST /v1/oidc/exchange`. The Worker verifies the signature against GitHub's JWKS (cached), `iss`,
  `aud`, `exp`/`nbf` (60 s of clock skew), `repository_id`, `repository_owner_id`, `workflow_ref`
  and `environment` against a configured publisher, then mints a token that can only `publish`
  this package and expires in 15 minutes.
- A first version cannot be published this way: the package must exist first, so trusted
  publishing never creates names.

## 7. Accounts and tokens

### 7.1 Sign-in on the site

As built: Google, GitHub, or a one-time code sent by email (Supabase Auth). Supabase links
identities that share a verified email. An account must have a verified email to publish (every
method gives one).

### 7.2 `prismio login`: device authorization

1. The CLI calls `POST /v1/cli/login` and gets a device code (kept by the CLI, stored hashed), a
   user code (`WDJB-MJHT`: 8 letters from an alphabet without lookalikes), and
   `https://packages.prismio.org/cli`.
2. The user opens the page, signs in with any method, types or confirms the code, and sees the
   requesting machine's name, IP country and time with a warning: *only approve if you just ran
   `prismio login` yourself*. Approve or deny.
3. The CLI polls `POST /v1/cli/token` every 5 s and receives a registry token on approval.

The code lasts 10 minutes and works once. Why a device flow and not a localhost redirect: it
works over SSH and in containers, and opens no local port.

`prismio login --token` reads a token from stdin, never from an argument (arguments are visible to
other users in `ps`).

### 7.3 Registry tokens

- Format `pio_` + 32 random bytes in base62 + a 6-character checksum. The prefix lets GitHub
  secret scanning find leaked ones (join the partner program); the checksum lets the CLI reject a
  mistyped token offline.
- Stored as SHA-256 only. Shown once at creation. The first 8 characters are stored for display.
- **Scopes:** `publish` (new versions of existing packages), `publish:new` (also create
  packages), `state` (pause/resume), `delete`, `org` (manage members and trusted publishers).
  Optional restriction to package names or `@org/*`.
- Expiry: default 90 days, maximum 365. `last_used_at` and IP recorded. Revocable on the site and
  with `prismio logout`.
- The CLI stores its token in the config directory (`~/.config/prismio/credentials` or the
  platform's equivalent), mode 0600, and refuses to read one that is group- or world-readable.
- Every Worker response that rejects a token says why (expired, revoked, missing scope) but never
  whether a token "almost" matched.

### 7.4 Two-factor authentication

Supabase TOTP. **Required** (session at `aal2`) for: deleting a version, adding or removing org
members, adding a trusted publisher, and creating a token with `delete` or `org` scope. Optional for
everything else. Recovery: codes generated at enrolment; support restores an account only from
the original sign-in identity.

### 7.5 Email notifications

To every org owner, for: a version published, paused, resumed or deleted; a token created; a
trusted publisher added; a member added or removed. Each says who, how (token name, trusted
publisher, site) and links to revoke. Needs a transactional email provider (Supabase's built-in
mail is for auth only); *assumed*: Resend, sending from `registry@prismio.org`.

## 8. Version lifecycle

| State | Can `prismio add` pick it | Builds with it in the lockfile | Reversible |
|---|---|---|---|
| `live` | yes | yes | — |
| `paused` | no; naming it without a lock entry is `UMS2920` with the author's reason | yes, with a warning | `resume` |
| `deleted` | no | no: `UMS2921`, unless already in the cache (warning) | **no**; the version can never be published again |
| `removed` | no | no, and a cached copy is refused and deleted | admins only |

- **`pause` / `resume`** (the short pair the maintainer asked for, in place of yank/unyank).
  Owner or publisher, any time, with an optional reason shown to users. A paused version stays
  downloadable, so nobody's lockfile breaks.
- **`delete`**: owner only, at `aal2`. The CLI and site show how many packages depend on that
  version and ask the user to type `@org/name@version`. The archive is deleted from R2 and purged
  from the CDN; the row stays forever with state `deleted`, so **the same version can never be
  published again**: a later "1.0.0" is never different code under a name people already trust.
- **`removed`** is the security takedown: an admin marks malware or a legal problem, with an
  advisory reason. The index tells clients to refuse even a cached copy.
- Deleting every version leaves the package name owned by its org. A package name is never
  released for someone else.
- **Orgs** cannot be renamed (every manifest naming them would break). An org can be deleted
  only when it has no packages, and its name is never reusable.
- **Account deletion** is blocked while the user is the last owner of an org with packages; they
  transfer ownership first. Audit rows keep the user ID; the email is removed.

## 9. Reading: index and downloads

- `https://cdn.prismio.org/index/<name>.json` (`@flux/charts` → `index/@flux/charts.json`): every
  version with its state, SHA-256, size, dependencies, minimum Prismio and publish time. Served
  with `Cache-Control: public, max-age=60` and an ETag, and purged on every change, so it is fresh
  within a minute even if a purge fails.
- `https://cdn.prismio.org/packages/<name>/<version>.tar.gz`: immutable, `Cache-Control: public,
  max-age=31536000, immutable`. A deleted file is purged.
- `GET registry.prismio.org/v1/download/<name>/<version>` redirects to it and counts the download
  in Workers Analytics Engine; a daily job adds the counts to the database for the site. The CLI
  goes through the redirect, so counts are real.
- First `add` trusts TLS and the index's hash. From then on the lockfile's hash is authoritative.
  (Signing beyond SHA-256 is out of scope: decided.)

## 10. Data model (Supabase Postgres)

```sql
accounts          (user_id uuid pk references auth.users, is_official bool, is_admin bool,
                   banned_at timestamptz, created_at)
orgs              (id, name text unique, normalized text unique, created_by, created_at,
                   deleted_at)
org_members       (org_id, user_id, role text check (role in ('owner','publisher')),
                   added_by, added_at, primary key (org_id, user_id))
packages          (id, org_id null /* null = official */, name, full_name text unique,
                   normalized text, description, repository, license, created_by, created_at,
                   unique (org_id, normalized))
package_versions  (id, package_id, version, sha256 char(64), size_bytes, unpacked_bytes,
                   file_count, manifest jsonb, dependencies jsonb, prismio_min,
                   state text check (state in ('uploading','failed','live','paused','deleted','removed')),
                   state_reason, published_by, published_via text, published_at, state_changed_at,
                   unique (package_id, version))
api_tokens        (id, user_id, name, token_hash char(64) unique, display_prefix, scopes text[],
                   restrict_to text[], created_at, expires_at, last_used_at, last_used_ip,
                   revoked_at)
trusted_publishers(id, package_id, repository_owner_id bigint, repository_id bigint,
                   repository text, workflow text, environment text null, created_by, created_at)
device_logins     (device_code_hash char(64) pk, user_code, status, user_id, ip, user_agent,
                   created_at, expires_at)
storage_usage     (scope text pk /* 'global' or org id */, bytes bigint)
audit_log         (id bigserial, at, actor_user_id, via, action, target, details jsonb, ip)
```

- `package_versions` rows are **never deleted**; a `failed` row is the only one a new attempt may
  take over (step 6 of §6.2 treats `failed` as absent). A trigger refuses `DELETE` on it.
- `audit_log` is append-only: a trigger refuses `UPDATE` and `DELETE` for every role.
- Public read: views over `packages`, `package_versions` (without `published_via` details),
  `orgs` (name only) with `SELECT` policies for `anon`. Nothing else is readable without the
  secret key.
- Run the Supabase security advisors before launch and after every migration.
- **Backups:** Supabase daily backups (Pro), plus a weekly `pg_dump` to a separate R2 bucket the
  Worker's binding cannot reach.

## 11. Limits

| Limit | Value | Why |
|---|---|---|
| Archive (compressed) | 10 MB | Packages are source only; crates.io uses 10 MB. The Worker holds it in memory (128 MB) with room for checking. The current 50 MB is sized for binaries |
| Unpacked | 50 MB | 5× the archive; a bomb stops here |
| Files | 5,000 | A large source package has hundreds |
| One file | 10 MB | Generated tables fit; datasets do not belong in a package |
| Path length / depth | 200 / 16 | Windows' 260-character limit minus the cache prefix |
| Dependencies per package | 100 | Each is a fetch; far above normal |
| Versions published | 10/hour, 30/day per user | A release train needs a few; a compromised token cannot flood |
| New packages | 5/day per user | Slows name squatting |
| New orgs | 3/day, 10 total per user | Slows org squatting |
| Tokens created | 10/hour per user | |
| Device logins started | 10 per 10 minutes per IP | Device codes are a phishing tool if unlimited |
| API reads (Worker) | 300/minute per IP | Index and archives are on the CDN and do not count |
| Storage per org | 1 GiB | No single actor can fill the registry |
| Storage total | 9 GiB (kept), alert at 80% | Below R2's 10 GB free tier, now from the database counter instead of a bucket listing |
| Token lifetime | 90 days default, 365 max; trusted-publisher token 15 min | |
| Device code | 10 min, single use | |

Rate limits use the Workers rate-limiting binding, keyed by user ID (writes) or IP (reads and
logins). Kill switches stay: `PUBLISH_DISABLED`, `DOWNLOADS_DISABLED`, plus `SIGNUPS_DISABLED`.

## 12. Threats and the answer to each

| Threat | Answer |
|---|---|
| Replacing a published version's code | Rows are permanent, R2 write is conditional, the lockfile hash is checked on every build, a deleted version is never republishable |
| Publishing under someone else's name | Org membership checked in the same transaction as the reservation |
| Stolen token | Scopes, restriction, expiry, secret-scanning prefix, email on every use that changes anything, one-click revoke |
| Compromised CI | Trusted publishing tied to repository and owner IDs, workflow and environment; 15-minute token |
| Malicious archive (path traversal, symlink, bomb, case collision) | Checked on the server *and* on extraction (§4.2, §6.3) |
| Code execution at install or build | Nothing from a dependency runs; git runs without hooks or exotic transports |
| Squatting and lookalikes | ASCII names, normalised uniqueness, "prismio" ban, rate limits, a never-published org can be reclaimed by a dispute to `security@prismio.org` after 180 days |
| Phishing a device code | Short life, single use, warning on the page with the requester's location, rate limit |
| Leaked Supabase key | The publishable key reads public views only; the secret key exists only as a Worker secret |
| XSS from a README on the site | Markdown rendered without raw HTML, links `rel="nofollow noopener"`, a strict CSP on `packages.prismio.org` |
| Cost exhaustion | Per-org and total storage caps, rate limits, CDN in front of every read |
| Losing the database | Daily backups plus a weekly dump the Worker cannot delete |

## 13. Edge cases

- Two publishes of the same version at once: the unique constraint lets one through; the other
  gets `409` naming the winner's publish time.
- Upload interrupted: the row is `failed` or reconciled (§6.2); the version is still free.
- R2 write succeeded, database commit failed: reconciled within 15 minutes.
- CDN purge failed: the index is at most 60 s stale; archives are immutable, so only a deleted
  one can be served from cache, and the client refuses it by the index state.
- A dependency's version paused or deleted after a project locked it: §8's table, with the
  author's reason in the message.
- Lockfile names a version the index does not list at all: `UMS2922` ("not in this registry").
- `PRISMIO_REGISTRY` points at another registry (staging): lockfile entries record the registry
  URL whenever it is not the default, and mixing registries in one graph is refused for now.
- Clock skew on OIDC tokens: 60 s leeway; anything beyond is refused with the server time.
- Offline with a cold cache: `--offline` fails naming what is missing.
- A package written for a newer Prismio than the project's compiler: isolated (§4.3.3), never
  refused just for that. `UMS2915` is for a package whose range has no release for this host.
- An isolated package's toolchain fails its hash check: refused, never retried with another
  release.
- Case-insensitive file systems: refused at publish (two paths equal under case folding), so no
  package extracts differently on macOS and Linux.
- A user removed from an org: their tokens restricted to that org stop working immediately, since
  membership is checked on every request, not stored in the token.
- An official package and an org package with the same import name (`json` and `@x/json`): the
  clash rule, `as` to resolve.

## 14. CLI

```
prismio add <name>[@<version>] [--dev | --build] [--as <alias>]
prismio add <name> --path <dir> | --git <url> --ref <ref>
prismio remove <name>
prismio update [<name>]          latest live version (exact), or move a git ref
prismio fetch                    fill the cache for offline work
prismio tree                     the graph, duplicates marked
prismio publish [--dry-run]
prismio pause <name>@<version> [--reason <text>]
prismio resume <name>@<version>
prismio delete <name>@<version>
prismio login [--token] | logout | whoami
prismio org create <org> | add <org> <user> --role owner|publisher | remove <org> <user>
prismio cache clean
```

Common flags: `--locked`, `--offline`. `add` with no version picks the newest `live` version and
writes it exactly. Every command that changes the manifest edits it through
`model/manifest_writer.psm`, preserving comments, and the result is formatted.

## 15. Order of work

1. **v0.4.0 foundation** (UMS_PLAN §5–5.2): calls as values, library output, local `path(...)`
   inputs, import and merge, the local v2 lockfile, and the `lib/` layout with shared artifacts.
2. **v0.5.0 manifest and lock extensions** (UMS_PLAN §6): scoped keys and `as`, the dedicated
   dev/build blocks, exact registry versions, and registry/Git lock entries. Reuse the local
   graph, import bindings and clash diagnostics. Fixtures in `ums/tests/` and `tests/`.
3. **Two versions in one build**: mangling, the type-error message, the native-code rule,
   `prismio tree`.
4. **Global cache, extraction checks, `git(...)`.** Fuzz the extractor with malformed tars.
4a. **Compatible ranges and isolated builds** (§4.3): `PRISMIO_COMPATIBLE_FROM`, the toolchain
   index, fetching a release, the island object with a private runtime, the `extern` interface,
   `UMS2916`. Test with a real older release building a C-ABI package into a current project, and
   check with `--verify` that no block crosses runtimes.
5. **Registry backend** in a staging environment (`staging-registry.prismio.org`, its own bucket
   and Supabase branch): schema migration, Worker rewrite, publish, index, tokens, device login,
   rate limits, audit log, reconcile job. A test suite against staging covering every §13 case.
6. **CLI:** `login`, `publish`, `add` from the registry, `pause`/`resume`/`delete`.
7. **Site:** package and version pages with states, org pages, tokens, trusted publishers, the
   `/cli` approval page, 2FA. Replace the sample data.
8. **Trusted publishing**, email notifications.
9. **Before launch:** Supabase Pro and Workers Paid; advisors clean; secrets rotated; restore a
   backup once; incident runbook (kill switches, token revocation, `removed`); `SECURITY.md` in
   both repositories names `security@prismio.org`.
10. **Later:** frontend folding of duplicates (§3.3.1), the per-package `--size-report`
    (BUDGET_PLAN §4), search, toolchain pinning.
11. **Docs** at every step that a user can see: the docs package-manager page (blocks, versions,
    `as`, the lockfile, the cache, publishing, pause/delete), a registry security page, and the
    developers UMS page.

Codes: `UMS29xx` is free (checked 2026-11-30).
