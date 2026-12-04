#!/usr/bin/env python3
"""gen0, gen1 and gen2 from whatever on this machine can start them: `prismio bootstrap`.

    python3 tools/bootstrap_chain.py                # build/gen0, build/gen1, build/gen2
    python3 tools/bootstrap_chain.py --promote      # and make gen2 this checkout's toolchain
    python3 tools/bootstrap_chain.py --seed         # the pinned seed only, nothing local

A seed is only needed when no compiler at hand can build the tree, so nothing is downloaded
until that is shown. It runs without any `prismio`, which also makes it the way in for a
machine whose installed one is too old to read build.ums. The starts, in order:

  1. the pinned seed, when it is already in the cache;
  2. this checkout's project host, if this machine promoted it (its `.trusted` stamp);
  3. build/gen2 of an earlier run of this script;
  4. an installed `prismio`: the one on PATH, and $PRISMIO_INSTALL or ~/.prismio;
  5. the pinned seed, downloaded.

**Whether a compiler can build the tree is found out, not declared.** A version number, or a
property in the pin, would be wrong exactly when someone edits src/. So a compiler is tried,
and since nothing vouches for it, what it produces must reach a fixed point: gen1 and gen2
emit the same IR for src/main.psm. Anything short of that moves on to the next start. A
start that failed on a tree, the cached seed included, is put last for that same tree, once
another start has shown the tree itself builds.

This is for people working on the compiler. The gate's `seed` check, CI and the seed tools use
`tools/bootstrap.py --seed`, which only ever means the seed, so a local compiler that is newer
than the pin cannot hide a pin that has fallen behind `src/`.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

import bootstrap
import stage0_store
from executable import resolve_executable
from source_toolchain import source_toolchain

REPO = Path(__file__).resolve().parent.parent
WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
GREEN = "" if WINDOWS else "\033[32m"
RED = "" if WINDOWS else "\033[31m"
GREY = "" if WINDOWS else "\033[90m"
RESET = "" if WINDOWS else "\033[0m"
STAMP_HEADER = "prismio-host-stamp 1\n"
# Seconds one compiler run may take in an attempt that started from a local compiler.
LOCAL_LIMIT = 900


class Failed(Exception):
    def __init__(self, reason: str, output: str = ""):
        super().__init__(reason)
        self.output = output


class Start:
    """One way to get gen0: a compiler on this machine, or the seed (compiler is None).

    `mark` is where a failure of this start on this tree is remembered."""

    def __init__(self, label: str, compiler: "Path | None" = None, seed: str = "",
                 mark: "Path | None" = None):
        self.label, self.compiler, self.seed, self.mark = label, compiler, seed, mark


# ----- which binaries may be run -------------------------------------------------------

def stamp_text(binary: Path) -> str:
    found = os.stat(binary)
    return (f"{STAMP_HEADER}{found.st_dev} {found.st_ino} {found.st_size} "
            f"{found.st_mtime_ns // 1_000_000_000} {found.st_mtime_ns % 1_000_000_000}\n")


def stamp_matches(binary: Path) -> bool:
    """The launcher's rule (compiler_host_stamp_matches, runtime/build_driver.c): a binary
    inside the project is run only if this machine made it. Not read on Windows, where the
    identity is a file index Python does not spell the same way: there, nothing inside the
    checkout is a start."""
    if WINDOWS:
        return False
    try:
        recorded = Path(f"{binary}.trusted").read_text(encoding="utf-8")
        return stamp_fields(recorded) == stamp_fields(stamp_text(binary))
    except (OSError, UnicodeDecodeError):
        return False


def stamp_fields(stamp: str) -> str:
    """The part of a stamp that has to match: all but the device number, which macOS can
    change under an unchanged file. None for text that is not a stamp."""
    if not stamp.startswith(STAMP_HEADER):
        return None
    return stamp[len(STAMP_HEADER):].partition(" ")[2]


def write_stamp(binary: Path) -> None:
    if not WINDOWS:
        Path(f"{binary}.trusted").write_text(stamp_text(binary), encoding="utf-8")


def inside(path: Path, directory: Path) -> bool:
    try:
        path.resolve().relative_to(directory.resolve())
        return True
    except ValueError:
        return False


def version_of(compiler: Path) -> str:
    """"prismio 0.3.0", or "" for something that does not run."""
    try:
        found = subprocess.run([str(compiler), "--version"], capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=30,
                               env=dict(os.environ, PRISMIO_INTERNAL_HOSTED="1"))
    except (OSError, subprocess.TimeoutExpired):
        return ""
    lines = found.stdout.strip().splitlines()
    return lines[0] if found.returncode == 0 and lines else ""


def local_compilers(repo: Path, out: Path) -> list:
    """(what it is, path) for each compiler here that may be run, the likeliest first."""
    found, seen = [], set()

    def add(what: str, path: Path) -> None:
        if path.is_file() and path.resolve() not in seen:
            seen.add(path.resolve())
            found.append((what, path.resolve()))

    for what, path in (("the project host", repo / ".prismio" / "build" / "release" / f"prismio{EXE}"),
                       ("an earlier gen2", out / f"gen2{EXE}")):
        if stamp_matches(path):
            add(what, path)
    installed = []
    on_path = shutil.which("prismio")
    if on_path:
        installed.append(Path(on_path))
    home = os.environ.get("PRISMIO_INSTALL") or str(Path.home() / ".prismio")
    installed.append(Path(home) / "bin" / f"prismio{EXE}")
    for path in installed:
        if not inside(path, repo):  # a PATH into the checkout is not an installation
            add("the installed compiler", path)
    return found


# ----- what has already failed ----------------------------------------------------------

def tree_key(repo: Path) -> str:
    """The content of everything a bootstrap builds from."""
    digest = hashlib.sha256()
    files = [repo / "build.ums", repo / "tools" / "bootstrap.py"]
    for directory in ("src", "std", "runtime"):
        files.extend(sorted((repo / directory).rglob("*")))
    for path in files:
        if path.is_file():
            data = path.read_bytes()
            digest.update(f"{path.relative_to(repo).as_posix()}\0{len(data)}\0".encode())
            digest.update(data)
    return digest.hexdigest()


def rejection(start: str, tree: str) -> Path:
    key = hashlib.sha256(f"{start}\0{tree}".encode()).hexdigest()
    return stage0_store.cache_root() / "rejected" / key


def identity(compiler: Path) -> str:
    found = os.stat(compiler)
    return f"{compiler}\0{found.st_size}\0{found.st_mtime_ns}"


# ----- one attempt -----------------------------------------------------------------------

def first_error(output: str) -> str:
    lines = [line.strip() for line in output.splitlines() if line.strip()]
    for line in lines:
        if "error" in line.lower():
            return line[:160]
    return lines[-1][:160] if lines else "no output"


def generation(repo: Path, out: Path, name: str, how: list, quiet: bool, keep: bool) -> Path:
    command = [sys.executable, str(repo / "tools" / "bootstrap.py"), "--repo", str(repo),
               *[str(a) for a in how], "--out", str(out / name)]
    if keep:
        command.append("--keep")
    started = time.monotonic()
    env = dict(os.environ)
    if quiet:  # an unvetted compiler may not come back; bootstrap.py stops it
        env.setdefault("PRISMIO_BOOTSTRAP_TIMEOUT", str(LOCAL_LIMIT))
    found = subprocess.run(command, cwd=repo, env=env, capture_output=quiet, text=True,
                           encoding="utf-8", errors="replace")
    if found.returncode != 0:
        output = (found.stdout or "") + (found.stderr or "") if quiet else ""
        raise Failed(f"{name} failed: {first_error(output)}" if output else f"{name} failed",
                     output)
    if quiet:
        print(f"{GREY}  {name} built ({time.monotonic() - started:.0f} s){RESET}", flush=True)
    return resolve_executable(out / name)


def fixed_point(repo: Path, out: Path, g2: Path) -> None:
    """gen1's IR for the compiler (what gen2 was built from, kept) equals gen2's."""
    work = out / f".bootstrap-gen2{EXE}"
    first = work / "compiler.ll"
    again = out / ".fixed-point.ll"
    # The same emitter directory both times: the IR names the std library by path.
    emitter = source_toolchain(g2, repo, work / "emitter")
    try:
        found = subprocess.run(
            [str(emitter), "build", str(repo / "src" / "main.psm"), "-o", str(again)],
            cwd=repo, capture_output=True, text=True, encoding="utf-8", errors="replace",
            env=dict(os.environ, PRISMIO_INTERNAL_HOSTED="1"), timeout=LOCAL_LIMIT)
    except subprocess.TimeoutExpired:
        raise Failed(f"gen2 emitted nothing in {LOCAL_LIMIT} s")
    try:
        if found.returncode != 0 or not again.is_file() or not first.is_file():
            raise Failed("gen2 cannot emit the compiler",
                         (found.stdout or "") + (found.stderr or ""))
        if first.read_bytes() != again.read_bytes():
            raise Failed("no fixed point: gen1 and gen2 emit different IR")
    finally:
        if again.is_file():
            again.unlink()


def attempt(repo: Path, out: Path, start: Start, keep: bool) -> Path:
    local = start.compiler is not None
    how = ["--compiler", start.compiler] if local else ["--seed"] + ([start.seed] if start.seed else [])
    work = out / f".bootstrap-gen2{EXE}"
    try:
        g0 = generation(repo, out, "gen0", how, local, keep)
        g1 = generation(repo, out, "gen1", ["--compiler", g0], local, keep)
        g2 = generation(repo, out, "gen2", ["--compiler", g1], local, keep or local)
        if local:
            fixed_point(repo, out, g2)
        return g2
    finally:
        if not keep:
            shutil.rmtree(work, ignore_errors=True)


# ----- the chain -------------------------------------------------------------------------

def starts(repo: Path, out: Path, tree: str):
    """Each start in turn, found only when the one before it has failed. One that failed on
    this tree before is kept for last: tried only when nothing else works."""
    try:
        pin = stage0_store.load_pin(repo)
    except stage0_store.StoreError as err:
        pin = None
        print(f"{GREY}no usable pin: {err}{RESET}")
    deferred = []

    def offer(start: Start):
        if start.mark.is_file():
            print(f"{GREY}leaving for last, it already failed on this tree: {start.label}{RESET}")
            deferred.append(start)
        else:
            yield start

    def seed(how: str) -> Start:
        return Start(f"the pinned seed {pin.digest[:16]} ({how})",
                     mark=rejection(f"seed {pin.digest}", tree))

    cached = pin is not None and stage0_store.cached(pin) is not None
    if cached:
        yield from offer(seed("cached"))
    for what, compiler in local_compilers(repo, out):
        version = version_of(compiler)
        label = f"{what}, {version or 'which does not run'} ({compiler})"
        if not version:
            print(f"{GREY}skipping {label}{RESET}")
            continue
        yield from offer(Start(label, compiler, mark=rejection(identity(compiler), tree)))
    if pin is not None and not cached:
        yield from offer(seed("downloaded"))
    yield from deferred


def chain(repo: Path, out: Path, args) -> Path:
    tree = tree_key(repo)
    if args.seed is not None:
        candidates = iter([Start(args.seed or "the pinned seed", seed=args.seed)])
    else:
        candidates = starts(repo, out, tree)
    failures = []
    for start in candidates:
        print(f"bootstrapping from {start.label}", flush=True)
        try:
            g2 = attempt(repo, out, start, args.keep)
        except Failed as failure:
            print(f"  cannot: {failure}", flush=True)
            failures.append((start, failure))
            continue
        # The tree builds, so what failed on it before was the start's doing.
        for failed, failure in failures:
            if failed.mark is not None:
                failed.mark.parent.mkdir(parents=True, exist_ok=True)
                failed.mark.write_text(f"{failed.label}\n{failure}\n", encoding="utf-8")
        if start.mark is not None and start.mark.is_file():
            start.mark.unlink()
        write_stamp(g2)
        print(f"{GREEN}Built {g2} from {start.label}{RESET}")
        if start.compiler is not None:
            print(f"{GREY}The pin was not needed and has not been checked; the gate's `seed` "
                  f"check does that.{RESET}")
        return g2
    for start, failure in failures:
        if failure.output:
            print(f"\n----- from {start.label} -----\n{failure.output.rstrip()[-4000:]}",
                  file=sys.stderr)
    print(f"{RED}FAILED: nothing here could build this tree ({len(failures)} tried)"
          f"{RESET}", file=sys.stderr)
    sys.exit(1)


def main() -> None:
    parser = argparse.ArgumentParser(description="Build gen0, gen1 and gen2.")
    parser.add_argument("--out", default="build", help="the directory the generations go in")
    parser.add_argument("--repo", default=str(REPO))
    parser.add_argument("--seed", nargs="?", const="", default=None, metavar="FILE",
                        help="start from the pinned seed (or from FILE) and nothing else")
    parser.add_argument("--keep", action="store_true", help="keep the intermediate files")
    parser.add_argument("--promote", action="store_true",
                        help="make gen2 this checkout's local toolchain")
    args = parser.parse_args()
    repo = Path(args.repo).resolve()
    out = Path(args.out)
    out = (out if out.is_absolute() else repo / out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    g2 = chain(repo, out, args)
    if args.promote:
        bootstrap.promote(repo, g2)


if __name__ == "__main__":
    main()
