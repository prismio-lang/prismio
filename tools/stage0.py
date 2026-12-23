#!/usr/bin/env python3
"""Cut, publish and inspect the pinned bootstrap seed: `prismio seed`.

    python3 tools/stage0.py --compiler build/gen2          # cut: a new seed, repinned
    python3 tools/stage0.py publish                        # upload the pin to its mirrors
    python3 tools/stage0.py status                         # the pin, the cache, the mirrors
    python3 tools/stage0.py verify                         # re-cut from built_from and compare
    python3 tools/stage0.py fetch                          # into the cache; prints the path

The seed is LLVM IR for src/main.psm, the only way to build a first compiler on a machine
that has none. Git holds `bootstrap/zstage.json` -- its hash, size, the commit it was cut
from and the mirrors -- and never the IR itself. tools/stage0_store.py is the store.

What `cut` guarantees:
  * the inputs (src/, std/, runtime/, build.ums) are committed, so `built_from` names them;
  * the IR carries no target triple or data layout, and the libc names that differ per
    platform are calls into program_support.c, so clang can compile it on any host;
  * the compiler is deterministic, and a compiler built from the cut alone emits the cut
    again. That is the proof it bootstraps, and it refuses a stale build/gen2: one that
    emits something this tree's compiler would not.

Cut a new one when `src/` starts to need something the pin cannot compile, not on every
commit: a stale pin is harmless as long as the compiler it produces can build the tree.
"""
import argparse
import datetime
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import stage0_store
from executable import resolve_executable
from source_toolchain import source_toolchain
from stage0_store import StoreError, mark, paint

REPO = Path(__file__).resolve().parent.parent
WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""

# What the seed is built from. A change here that is not committed is not in `built_from`.
INPUTS = ("src", "std", "runtime", "build.ums")

# No date, commit or path: the same tree has to give the same bytes.
HEADER = """\
; Prismio bootstrap seed -- LLVM IR for the Prismio compiler (src/main.psm).
;
; A new platform has no prismio binary to compile src/main.psm with, and this is the
; smallest artifact that breaks that cycle. It is not in git: bootstrap/zstage.json pins
; it by SHA-256 (tools/stage0_store.py).
;
; Deliberately carries no 'target triple' or 'target datalayout' line, so clang
; targets whatever host it runs on. That is safe here because the IR is entirely
; target-neutral: every function signature uses only i1/i8/i32/ptr/void, no struct
; is passed by value, and there are no byval/sret attributes or target intrinsics.
; The libc names that differ per platform -- errno's accessor, the console write,
; EAGAIN -- are calls to rt_seed_* in runtime/program_support.c (PRISMIO_SEED_IR).
;
; Rebuild with: prismio seed (tools/stage0.py)
;
"""


class CutError(Exception):
    pass


def this_host() -> str:
    return f"{platform.system()}-{platform.machine()}".lower()


def git(repo: Path, *arguments) -> str:
    # Without the file-system monitor: a daemon that has stopped answering hangs `status`.
    found = subprocess.run(["git", "-c", "core.fsmonitor=false", "-C", str(repo), *arguments],
                           capture_output=True,
                           text=True, encoding="utf-8", errors="replace")
    if found.returncode != 0:
        raise CutError(f"git {' '.join(arguments)} failed: {found.stderr.strip()}")
    return found.stdout


def committed_head(repo: Path) -> str:
    """HEAD, refused unless every input of the seed is exactly what HEAD holds."""
    dirty = git(repo, "status", "--porcelain", "--untracked-files=all", "--", *INPUTS)
    if dirty.strip():
        listed = dirty.rstrip().splitlines()
        shown = "\n".join(f"  {line}" for line in listed[:12])
        if len(listed) > 12:
            shown += f"\n  ... and {len(listed) - 12} more"
        raise CutError("uncommitted changes in what the seed is built from, so no commit "
                       f"would name it:\n{shown}\ncommit them (or set them aside) first")
    return git(repo, "rev-parse", "HEAD").strip()


# A private constant holding a C string: `@name = ... constant [N x i8] c"bytes\00"`.
STRING = re.compile(r'\[(\d+) x i8\] c"([^"]*)\\00"')
SYMBOL = re.compile(r"@[-\w.$]+")


def relocate(lines: list, library: str) -> str:
    """The IR with every path under `library` renamed to `std/...`.

    The compiler finds `std.*` beside its own executable and records those absolute paths
    for run-time failure messages, so without this the seed would name the cutting
    machine's directories and no other directory could reproduce it. These strings are
    NUL-terminated and carry no length anywhere else, so the array type is all that moves
    -- and the constant's name, which holds a hash of the old path, so it is numbered anew.
    """
    prefix = library.replace("\\", "/").encode("utf-8") + b"/"

    def renamed(found):
        data = re.sub(rb"\\(\\|[0-9A-Fa-f]{2})",
                      lambda m: b"\\" if m.group(1) == b"\\" else bytes([int(m.group(1), 16)]),
                      found.group(2).encode("utf-8"))
        slashed = data.replace(b"\\", b"/")
        if not slashed.startswith(prefix):
            return found.group(0)
        name = b"std/" + slashed[len(prefix):]
        escaped = "".join(chr(b) if 32 <= b < 127 and b not in (34, 92) else f"\\{b:02X}"
                          for b in name)
        return f'[{len(name) + 1} x i8] c"{escaped}\\00"'

    names = {}
    for index, line in enumerate(lines):
        if line.startswith("@") and 'x i8] c"' in line:
            moved = STRING.sub(renamed, line)
            if moved != line:
                lines[index] = moved
                names[SYMBOL.match(moved).group(0)] = f"@.stdpath.{len(names)}"
    body = "\n".join(lines)
    return SYMBOL.sub(lambda m: names.get(m.group(0), m.group(0)), body) if names else body


def emit(compiler: Path, repo: Path, work: Path) -> bytes:
    """The seed `compiler` emits for the tree at `repo`: stripped IR under the header."""
    work.mkdir(parents=True, exist_ok=True)
    # The seed holds every definition it runs, compiled against this tree's std/.
    emitter = source_toolchain(compiler, repo, work / "emitter")
    raw = work / "seed-raw.ll"
    if raw.exists():
        raw.unlink()
    # Built from the repository root with a relative path. The compiler records source
    # paths in the IR (the AIF profile keys), and an absolute one would put the cutting
    # machine's checkout location in the seed.
    env = dict(os.environ, PRISMIO_SEED_IR="1", PRISMIO_INTERNAL_HOSTED="1")
    found = subprocess.run([str(emitter), "build", "src/main.psm", "-o", str(raw)], cwd=repo,
                           env=env, capture_output=True, text=True, encoding="utf-8",
                           errors="replace")
    if found.returncode != 0 or not raw.is_file():
        raise CutError(f"{compiler.name} could not build src/main.psm:\n"
                       f"{((found.stdout or '') + (found.stderr or '')).strip()[-3000:]}")
    # Strip CR so a seed cut on a CRLF checkout matches one cut elsewhere, and drop the
    # target directives.
    lines = raw.read_bytes().decode("utf-8").replace("\r\n", "\n").split("\n")
    drop = re.compile(r"^target (triple|datalayout)\s*=")
    library = str(emitter.parent.parent / "stdlib")
    body = relocate([line for line in lines if not drop.match(line)], library)
    if str(work.resolve()) in body:
        raise CutError(f"the IR still names {work}: the seed would depend on where it was cut")
    return (HEADER + body).encode("utf-8")


def bootstrap(repo: Path, out: Path, *how) -> Path:
    """One generation, by the tree's own tools/bootstrap.py (its source list is its own)."""
    found = subprocess.run([sys.executable, str(repo / "tools" / "bootstrap.py"),
                            "--repo", str(repo), *[str(a) for a in how], "--out", str(out)],
                           cwd=repo)
    if found.returncode != 0:
        raise CutError("the bootstrap failed (its output is above)")
    return resolve_executable(out)


def cut(repo: Path, compiler_path: str) -> None:
    head = committed_head(repo)
    compiler = resolve_executable(compiler_path)
    if not compiler.is_file():
        raise CutError(f"no compiler at {compiler}: run `prismio bootstrap` first")
    work = repo / "build" / ".seed"
    shutil.rmtree(work, ignore_errors=True)
    print(f"cutting from {head[:12]} with {compiler}", flush=True)
    seed = emit(compiler, repo, work / "first")
    if emit(compiler, repo, work / "second") != seed:
        raise CutError("the compiler is not deterministic: two builds of src/main.psm differ")

    print("checking that it bootstraps", flush=True)
    candidate = work / "seed.ll"
    candidate.write_bytes(seed)
    generation = bootstrap(repo, work / "check" / f"g0{EXE}", "--seed", candidate)
    if emit(generation, repo, work / "third") != seed:
        raise CutError(f"a compiler built from the cut emits something else, so {compiler.name} "
                       "does not match this tree: run `prismio bootstrap`, then cut again")
    if committed_head(repo) != head:
        raise CutError("HEAD moved while the seed was being cut; cut again")

    digest, size = stage0_store.store(seed)
    try:
        mirrors = stage0_store.load_pin(repo).mirrors
    except StoreError:
        mirrors = stage0_store.DEFAULT_MIRRORS
    pin = stage0_store.Pin(digest, size, head, datetime.date.today().isoformat(), this_host(),
                           mirrors)
    path = stage0_store.write_pin(repo, pin)
    shutil.rmtree(work, ignore_errors=True)
    packed = stage0_store.cache_root() / pin.asset
    print(f"\n{mark('ok')} Cut seed {digest[:16]} ({size:,} bytes, {packed.stat().st_size:,} compressed) "
          f"and pinned it in {path.relative_to(repo).as_posix()}")
    print("publish with: prismio seed publish")


def publish(repo: Path) -> None:
    pin = stage0_store.load_pin(repo)
    results = stage0_store.publish(pin)
    served = sum(state in ("served", "uploaded") for _, state, _ in results)
    total = f"{served} of {len(results)} mirrors serve seed {pin.digest[:16]}"
    if any(state in ("failed", "pending") for _, state, _ in results) or not served:
        print()
        raise CutError(total)
    print(f"\n{mark('ok')} {total}")
    if served < len(results):
        print("The gate's stage0_published check wants every mirror in the pin to serve it.")
    elif git(repo, "status", "--porcelain", "--", stage0_store.PIN.as_posix()).strip():
        print(f"  next: git commit {stage0_store.PIN.as_posix()}")


def status(repo: Path) -> None:
    pin = stage0_store.load_pin(repo)
    found = stage0_store.cached(pin)

    def row(label: str, value: str) -> None:
        print(f"{paint(f'{label:<12}', 'dim')}{value}", flush=True)

    row("pin", stage0_store.PIN.as_posix())
    row("seed", f"sha256:{pin.digest} ({pin.size:,} bytes)")
    row("built from", f"{pin.built_from}  (cut {pin.cut or 'on an unrecorded day'}"
                      f"{', on ' + pin.host if pin.host else ''})")
    row("cache", str(found) if found else f"not cached in {stage0_store.cache_root()}")
    missing = stage0_store.r2_missing()
    row("R2 upload", f"needs {', '.join(missing)}" if missing else "credentials are set")
    print()
    for mirror in pin.mirrors:
        line = stage0_store.Line(stage0_store.mirror_name(mirror)[0])
        ok, reason = stage0_store.serves(pin, mirror, line.progress("checking"))
        line.done("ok" if ok else "bad", "serves it" if ok else "MISSING",
                  stage0_store.mirror_name(mirror)[1])
        if not ok:
            print(f"             {reason}")


def verify(repo: Path) -> None:
    pin = stage0_store.load_pin(repo)
    pinned = stage0_store.fetch(pin)
    if pin.host and pin.host != this_host():
        print(f"note: the pin was cut on {pin.host} and this is {this_host()}; nothing has yet "
              "shown that a cut is identical across hosts")
    with tempfile.TemporaryDirectory(prefix="prismio-seed-verify-") as temporary:
        tree = Path(temporary).resolve() / "tree"
        # A clone of its own, so the checkout and its .git are not touched.
        git(repo, "clone", "--quiet", "--shared", "--no-checkout", str(repo), str(tree))
        try:
            git(tree, "checkout", "--quiet", "--detach", pin.built_from)
        except CutError:
            raise CutError(f"this clone does not have commit {pin.built_from} "
                           "(a shallow checkout? `git fetch --unshallow`)")
        # llvm-paths.json and the response files build.ums names. Their paths are absolute,
        # so the LLVM itself stays where it is.
        provisioned = repo / "third_party"
        for record in provisioned.glob("llvm*.*"):
            if record.is_file():
                (tree / "third_party").mkdir(exist_ok=True)
                shutil.copyfile(record, tree / "third_party" / record.name)
        out = Path(temporary).resolve() / "out"
        g0 = bootstrap(tree, out / "g0" / f"g0{EXE}", "--seed", pinned)
        g1 = bootstrap(tree, out / "g1" / f"g1{EXE}", "--compiler", g0)
        again = emit(g1, tree, out / "emit")

    def body(data: bytes) -> bytes:  # the header is the cutting tool's, not the tree's
        return re.sub(rb"\A(;[^\n]*\n)+", b"", data)

    if body(again) != body(pinned.read_bytes()):
        raise CutError(f"{pin.built_from[:12]} does not reproduce seed {pin.digest[:16]}")
    print(f"{mark('ok')} Verified: {pin.built_from[:12]} reproduces seed {pin.digest[:16]}")


def main() -> None:
    parser = argparse.ArgumentParser(description="Cut, publish or inspect the pinned bootstrap seed.")
    parser.add_argument("command", nargs="?", default="cut",
                        choices=("cut", "publish", "status", "verify", "fetch"))
    parser.add_argument("--compiler", default=str(Path("build") / "gen2"),
                        help="the compiler `cut` uses (default build/gen2)")
    parser.add_argument("--repo", default=str(REPO))
    args = parser.parse_args()
    repo = Path(args.repo).resolve()
    compiler = Path(args.compiler)
    if not compiler.is_absolute():
        compiler = repo / compiler
    try:
        if args.command == "cut":
            cut(repo, str(compiler))
        elif args.command == "publish":
            publish(repo)
        elif args.command == "status":
            status(repo)
        elif args.command == "verify":
            verify(repo)
        else:
            print(stage0_store.fetch(stage0_store.load_pin(repo)))
    except (CutError, StoreError) as err:
        print(f"{paint('FAILED:', 'red', sys.stderr)} {err}", file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        print("\ninterrupted: nothing is overwritten, so the command is safe to run again",
              file=sys.stderr)
        sys.exit(130)


if __name__ == "__main__":
    main()
