"""The `seed` suite: the pinned bootstrap seed (tools/stage0.py, tools/stage0_store.py).

Everything happens in a small repository of its own under `scratch()`, holding copies of the
real tools, a stub tools/bootstrap.py and a stub compiler -- a Prismio program that "emits"
IR from src/main.psm. So cut, publish, fetch and verify run end to end, with their real git
checks, in seconds. That the real seed still builds the compiler is the gate's `seed` check,
and that its mirrors serve it is `stage0_published`.
"""
import hashlib
import http.server
import json
import lzma
import os
import shutil
import subprocess
import sys
import threading
from pathlib import Path

from harness.common import *

_TOOLS = ("stage0.py", "stage0_store.py", "download.py", "executable.py", "source_toolchain.py")

# `build src/main.psm -o <out>`: IR that depends on the tree's src/main.psm and on which
# compiler this is, with the target line a cut has to strip.
_STUB_COMPILER = '''import std.fs
import std.process
import std.string

fn main() -> Int {
    let source = readFile("src/main.psm")
    let mut text = "target triple = \\"stub\\"\\ndefine void @@FLAVOR@@() {}\\n"
    text = text + source
    if (!writeFile(process.args[4], text)) { return 1 }
    return 0
}
'''

# A "generation" is the stub compiler this tree would build, which the test names.
_STUB_BOOTSTRAP = '''import argparse, os, shutil
parser = argparse.ArgumentParser()
for name in ("--repo", "--seed", "--compiler", "--out"):
    parser.add_argument(name)
args = parser.parse_args()
os.makedirs(os.path.dirname(args.out), exist_ok=True)
shutil.copy2(os.environ["STUB_GENERATION"], args.out)
'''

# Run in a process of its own, with a copy of tools/ first on the path.
_UNITS = r'''
import datetime, hashlib, http.server, lzma, os, sys, threading
from pathlib import Path
import bootstrap, stage0_store as store

repo, work = Path(sys.argv[1]), Path(sys.argv[2])

# AWS's worked examples: "Signature Calculations for the Authorization Header", Amazon S3.
KEY = ("AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "us-east-1", "s3",
       datetime.datetime(2013, 5, 24))
get = store.sigv4("GET", "https://examplebucket.s3.amazonaws.com/test.txt",
                  {"range": "bytes=0-9"}, hashlib.sha256(b"").hexdigest(), *KEY)
assert get["Authorization"].endswith(
    "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41"), get
put = store.sigv4("PUT", "https://examplebucket.s3.amazonaws.com/test%24file.text",
                  {"date": "Fri, 24 May 2013 00:00:00 GMT",
                   "x-amz-storage-class": "REDUCED_REDUNDANCY"},
                  hashlib.sha256(b"Welcome to Amazon S3.").hexdigest(), *KEY)
assert put["Authorization"].endswith(
    "Signature=98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd"), put

# The bucket requests, against a server that holds what it is sent.
held, seen = {}, []
class Bucket(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_HEAD(self):
        self.send_response(200 if self.path in held else 404); self.end_headers()
    def do_PUT(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        seen.append((self.headers["Authorization"],
                     self.headers["x-amz-content-sha256"] == hashlib.sha256(body).hexdigest()))
        held[self.path] = body
        self.send_response(200); self.end_headers()
server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Bucket)
threading.Thread(target=server.serve_forever, daemon=True).start()
os.environ.update(PRISMIO_STAGE0_R2_ACCOUNT="acct", PRISMIO_STAGE0_R2_ACCESS_KEY="id",
                  PRISMIO_STAGE0_R2_SECRET="secret",
                  PRISMIO_STAGE0_R2_ENDPOINT=f"http://127.0.0.1:{server.server_port}")
assert store._r2_request("HEAD", "seed/x.ll.xz") == 404
assert store._r2_request("PUT", "seed/x.ll.xz", b"bytes") == 200
assert store._r2_request("HEAD", "seed/x.ll.xz") == 200
assert held == {"/prismio-bootstrap/seed/x.ll.xz": b"bytes"}, held
assert seen[0][0].startswith("AWS4-HMAC-SHA256 Credential=id/") and seen[0][1], seen
server.shutdown()

# tools/bootstrap.py --seed: the pin, a .ll file, a .ll.xz file.
out = work / "ir.ll"
bootstrap.write_seed(repo, "", out)
pinned = out.read_bytes()
assert hashlib.sha256(pinned).hexdigest() == store.load_pin(repo).digest
(work / "other.ll.xz").write_bytes(lzma.compress(b"; packed\n"))
bootstrap.write_seed(repo, str(work / "other.ll.xz"), out)
assert out.read_bytes() == b"; packed\n"
(work / "other.ll").write_bytes(b"; plain\n")
bootstrap.write_seed(repo, str(work / "other.ll"), out)
assert out.read_bytes() == b"; plain\n"

# A GitHub release, stubbed. The link must not be asked for before the file is uploaded, and
# a link that is slow to appear is waited for.
import contextlib, io, json, shutil
url = "https://github.com/o/r/releases/download/seeds/"
pin = store.load_pin(repo)
pin.mirrors = [url]
real_pull, calls = store.pull, []


def publish_to(assets, missing):
    """The state publish reports when the link answers 404 `missing` times."""
    del calls[:]
    left = [missing]

    def gh(*arguments):
        calls.append(arguments[1])
        out = json.dumps({"assets": [{"name": n} for n in assets], "isDraft": False})
        return type("Ran", (), {"returncode": 0, "stdout": out, "stderr": ""})()

    def pull(pin, mirror, into, progress=None):
        calls.append("get")
        if left[0]:
            left[0] -= 1
            raise store.StoreError("404")

    store._gh, store.pull, store.time.sleep = gh, pull, lambda seconds: None
    shutil.which = lambda name: name
    with contextlib.redirect_stdout(io.StringIO()):
        return store.publish(pin)[0][1]


assert publish_to([], 3) == "uploaded" and calls == ["view", "upload"] + ["get"] * 4, calls
assert publish_to([], 99) == "pending" and calls.count("upload") == 1, calls
assert publish_to([pin.asset], 0) == "served" and "upload" not in calls, calls
store.pull = real_pull
print("units ok")
'''


@harness_test("seed_store", suite="seed", resources={"cpu": 2, "mem": 1000}, timeout=600,
              reads=["tools/stage0.py", "tools/stage0_store.py", "tools/download.py",
                     "tools/executable.py", "tools/source_toolchain.py", "tools/bootstrap.py"])
def run_seed_store_test():
    """The seed's life, in a repository of its own: cut (refusing a dirty tree and a stale
    compiler), publish (never overwriting), fetch (falling back past a dead, a corrupt, a
    garbage and an oversized mirror) and verify."""
    print(f"\n{BLUE}--- Running seed_store ---{RESET}")
    root = scratch().resolve() / "seed"
    shutil.rmtree(root, ignore_errors=True)
    repo, cache = root / "repo", root / "cache"
    problems = []

    def expect(condition, message, found=None):
        if not condition:
            detail = "" if found is None else f"\n{(found.stdout + found.stderr)[-2000:]}"
            problems.append(message + detail)
        return condition

    empty = root / "gitconfig"
    empty.parent.mkdir(parents=True)
    empty.write_text("")
    env = dict(os.environ, PRISMIO_CACHE_DIR=str(cache), GIT_CONFIG_GLOBAL=str(empty),
               GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
               GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid",
               NO_PROXY="127.0.0.1", no_proxy="127.0.0.1", PYTHONDONTWRITEBYTECODE="1")
    for name in list(env):
        if name.startswith("PRISMIO_STAGE0_"):
            del env[name]

    def run(*command, cwd=repo, **extra):
        return subprocess.run([str(c) for c in command], cwd=str(cwd), capture_output=True,
                              text=True, encoding="utf-8", errors="replace",
                              env=dict(env, **extra), timeout=300)

    def git(*arguments):
        found = run("git", *arguments)
        if found.returncode != 0:
            raise RuntimeError(f"git {arguments}: {found.stderr}")
        return found.stdout.strip()

    # The stub compilers: `now` is what this tree builds, `stale` an older one.
    suffix = ".exe" if os.name == "nt" else ""
    stubs = {}
    for flavor in ("now", "stale"):
        source = root / f"{flavor}.psm"
        source.write_text(_STUB_COMPILER.replace("@@FLAVOR@@", "@" + flavor), encoding="utf-8")
        stubs[flavor] = root / f"{flavor}{suffix}"
        found = run(PRISMIO_EXE, "build", source, "-o", stubs[flavor], cwd=root,
                    PRISMIO_INTERNAL_HOSTED="1")
        if not expect(found.returncode == 0, "the stub compiler did not build", found):
            return report(problems)
    generation = {"STUB_GENERATION": str(stubs["now"])}

    for directory in ("src", "std", "runtime", "tools"):
        (repo / directory).mkdir(parents=True)
    (repo / "src" / "main.psm").write_text("; version one\n")
    (repo / "std" / "core.psm").write_text("// std\n")
    (repo / "runtime" / "r.c").write_text("/* runtime */\n")
    (repo / "build.ums").write_text("// manifest\n")
    (repo / ".gitignore").write_text("build/\n*.ll\n")
    for name in _TOOLS:
        shutil.copyfile(PROJECT_ROOT / "tools" / name, repo / "tools" / name)
    (repo / "tools" / "bootstrap.py").write_text(_STUB_BOOTSTRAP)
    git("init", "--quiet")
    git("add", "-A")
    git("commit", "--quiet", "-m", "one")
    first = git("rev-parse", "HEAD")
    (repo / "src" / "main.psm").write_text("; version two\n")
    git("commit", "--quiet", "-am", "two")
    head = git("rev-parse", "HEAD")

    def stage0(*arguments, **extra):
        return run(sys.executable, repo / "tools" / "stage0.py", *arguments,
                   **dict(generation, **extra))

    # ----- cut
    (repo / "src" / "main.psm").write_text("; uncommitted\n")
    found = stage0("--compiler", stubs["now"])
    expect(found.returncode != 0 and "uncommitted changes" in found.stderr,
           "a cut of a dirty src/ was not refused", found)
    git("checkout", "--quiet", "--", "src")
    (repo / "std" / "new.psm").write_text("// untracked\n")
    found = stage0("--compiler", stubs["now"])
    expect(found.returncode != 0 and "uncommitted changes" in found.stderr,
           "a cut with an untracked file in std/ was not refused", found)
    (repo / "std" / "new.psm").unlink()
    found = stage0("--compiler", stubs["stale"])
    expect(found.returncode != 0 and "does not match this tree" in found.stderr,
           "a stale compiler was not refused", found)
    pin_path = repo / "bootstrap" / "zstage.json"
    expect(not pin_path.exists(), "a refused cut wrote a pin")
    found = stage0("--compiler", stubs["now"])
    if not expect(found.returncode == 0 and pin_path.is_file(), "the cut failed", found):
        return report(problems)
    expect("publish with: prismio seed publish" in found.stdout, "no next step named", found)
    pin = json.loads(pin_path.read_text())
    digest = pin["seed"].split(":", 1)[1]
    stored = cache / "stage0" / f"{digest}.ll"
    expect(pin["built_from"] == head, f"built_from is {pin['built_from']}, not HEAD {head}")
    expect(stored.is_file() and stored.stat().st_size == pin["size"], "the seed is not cached")
    text = stored.read_text() if stored.is_file() else ""
    expect("version two" in text and "target triple" not in text.split("Rebuild with")[1],
           f"the cut is not the stripped IR: {text[-300:]!r}")
    packed = cache / "stage0" / f"{digest}.ll.xz"
    expect(packed.is_file() and lzma.decompress(packed.read_bytes()) == stored.read_bytes(),
           "the compressed seed does not match")
    found = stage0("--compiler", stubs["now"])
    expect(found.returncode == 0 and json.loads(pin_path.read_text())["seed"] == pin["seed"],
           "cutting the same commit twice gave another seed", found)

    # ----- publish, to directories
    def repin(*mirrors):
        pin["mirrors"] = list(mirrors)
        pin_path.write_text(json.dumps(pin, indent=2))

    good, taken = root / "mirrors" / "good", root / "mirrors" / "taken"
    taken.mkdir(parents=True)
    (taken / f"{digest}.ll.xz").write_bytes(lzma.compress(b"something else"))
    repin(good.as_uri() + "/")
    found = stage0("publish")
    expect(found.returncode == 0 and (good / f"{digest}.ll.xz").is_file(),
           "publish to a directory failed", found)
    found = stage0("publish")
    expect(found.returncode == 0 and "already there" in found.stdout,
           "a second publish did not find it there", found)
    before = (taken / f"{digest}.ll.xz").read_bytes()
    repin(taken.as_uri() + "/")
    found = stage0("publish")
    expect(found.returncode != 0 and "Nothing is overwritten" in found.stdout
           and (taken / f"{digest}.ll.xz").read_bytes() == before,
           "publish overwrote, or did not refuse, another file", found)
    repin("https://example.invalid/seed/")
    found = stage0("publish")
    expect(found.returncode != 0 and "skipped" in found.stdout,
           "a mirror nothing can upload to did not fail the publish", found)

    # ----- fetch, past bad mirrors
    served = root / "web"
    contents = {
        "corrupt": lzma.compress(b"x" * pin["size"]),
        "garbage": b"<html>not found</html>",
        "oversized": lzma.compress(b"x" * (pin["size"] + 4096)),
        "good": (good / f"{digest}.ll.xz").read_bytes(),
    }
    for name, data in contents.items():
        (served / name).mkdir(parents=True)
        (served / name / f"{digest}.ll.xz").write_bytes(data)

    class Quiet(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **k):
            super().__init__(*a, directory=str(served), **k)

        def log_message(self, *a):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Quiet)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        base = f"http://127.0.0.1:{server.server_port}/"
        bad = [base + name + "/" for name in ("dead", "corrupt", "garbage", "oversized")]
        repin(*bad)
        other = {"PRISMIO_CACHE_DIR": str(root / "cache2")}
        found = stage0("fetch", **other)
        expect(found.returncode != 0 and "no mirror serves" in found.stderr,
               "a fetch from bad mirrors alone did not fail", found)
        left = list((root / "cache2" / "stage0").glob("*"))
        expect(not left, f"a refused download was left in the cache: {left}")
        repin(*bad, base + "good/")
        found = stage0("fetch", **other)
        path = Path(found.stdout.strip() or ".")
        expect(found.returncode == 0 and path.is_file() and path.read_bytes() == stored.read_bytes(),
               "fetch did not fall back to the good mirror, or printed more than the path", found)
        found = stage0("status", **other)
        expect(found.returncode == 0 and found.stdout.count("MISSING") == 4
               and found.stdout.count("serves it") == 1, "status misreports the mirrors", found)
        path.write_bytes(b"edited")
        found = stage0("fetch", **other)
        expect(found.returncode == 0 and path.read_bytes() == stored.read_bytes(),
               "an edited cache entry was trusted", found)
    finally:
        server.shutdown()

    # ----- verify
    repin(good.as_uri() + "/")
    found = stage0("verify")
    expect(found.returncode == 0 and "reproduces seed" in found.stdout, "verify failed", found)
    pin["built_from"] = first
    repin(good.as_uri() + "/")
    found = stage0("verify")
    expect(found.returncode != 0 and "does not reproduce" in found.stderr,
           "verify accepted a commit that does not give the seed", found)
    pin["built_from"] = head
    repin(good.as_uri() + "/")

    # ----- bootstrap.py --seed, and the signer
    tools = root / "tools"
    shutil.copytree(repo / "tools", tools)
    shutil.copyfile(PROJECT_ROOT / "tools" / "bootstrap.py", tools / "bootstrap.py")
    (root / "units.py").write_text(_UNITS, encoding="utf-8")
    found = run(sys.executable, "-c",
                "import sys, runpy; sys.path.insert(0, sys.argv[1]); sys.argv = sys.argv[2:]; "
                "runpy.run_path(sys.argv[0], run_name='__main__')",
                tools, root / "units.py", repo, root, cwd=root)
    expect(found.returncode == 0 and "units ok" in found.stdout, "the unit checks failed", found)

    return report(problems)


def report(problems) -> bool:
    for problem in problems:
        print(f"{RED}[FAIL]{RESET} {problem}")
    if not problems:
        print(f"{GREEN}[PASS]{RESET} seed")
    return not problems


# A stub with a version: what the chain asks a candidate before it tries it.
_STUB_CANDIDATE = """import std.fs
import std.io
import std.process
import std.string

fn main() -> Int {
    if (process.args[1].equals("--version")) {
        println("prismio stub-@@FLAVOR@@")
        return 0
    }
    if (!writeFile(process.args[4], readFile("src/main.psm"))) { return 1 }
    return 0
}
"""

# One generation, as the chain asks for it. A candidate whose version says `old` cannot build
# the tree; one that says `drift` builds generations that never reach a fixed point.
_CHAIN_BOOTSTRAP = """import argparse, os, shutil, subprocess, sys
parser = argparse.ArgumentParser()
for name in ("--repo", "--compiler", "--out"):
    parser.add_argument(name)
parser.add_argument("--seed", nargs="?", const="")
parser.add_argument("--keep", action="store_true")
args = parser.parse_args()
out = args.out + (".exe" if os.name == "nt" else "")
version = ""
if args.compiler:
    version = subprocess.run([args.compiler, "--version"], capture_output=True, text=True).stdout
if "old" in version:
    sys.exit("error: this compiler cannot read the tree")
if not args.compiler and "past the seed" in open(os.path.join(args.repo, "src", "main.psm")).read():
    sys.exit("error: the seed cannot read the tree")
if not args.compiler:
    sys.path.insert(0, os.environ["CHAIN_TOOLS"])
    import pathlib, stage0_store
    try:
        stage0_store.fetch(stage0_store.load_pin(pathlib.Path(args.repo)))
    except stage0_store.StoreError as err:
        sys.exit("error: " + str(err))
os.makedirs(os.path.dirname(out), exist_ok=True)
shutil.copy2(os.environ["STUB_GENERATION"], out)
drifting = os.path.join(os.path.dirname(out), "drifting")
if "drift" in version:
    open(drifting, "w").close()
if os.path.basename(out).startswith("gen2") and args.keep:
    work = os.path.join(os.path.dirname(out), ".bootstrap-" + os.path.basename(out))
    os.makedirs(work, exist_ok=True)
    ir = open(os.path.join(args.repo, "src", "main.psm"), newline="").read()
    if os.path.exists(drifting):
        os.remove(drifting)
        ir += "drifted"
    open(os.path.join(work, "compiler.ll"), "w", newline="").write(ir)
"""


@harness_test("seed_bootstrap_chain", suite="seed", resources={"cpu": 2, "mem": 1000},
              timeout=600,
              reads=["tools/bootstrap_chain.py", "tools/bootstrap.py", "tools/stage0_store.py",
                     "tools/download.py", "tools/executable.py", "tools/source_toolchain.py"])
def run_seed_bootstrap_chain_test():
    """`prismio bootstrap`: nothing is downloaded while something here can build the tree; a
    compiler is taken on what it does, not what it says; one that failed is not tried on the
    same tree twice; a binary the checkout brought is not run."""
    print(f"\n{BLUE}--- Running seed_bootstrap_chain ---{RESET}")
    root = scratch().resolve() / "chain"
    shutil.rmtree(root, ignore_errors=True)
    repo, cache, home = root / "repo", root / "cache", root / "home"
    tools = root / "tools"
    suffix = ".exe" if os.name == "nt" else ""
    problems = []

    for directory in (repo / "src", repo / "std", repo / "runtime", repo / "tools",
                      repo / "bootstrap", tools, home / "bin"):
        directory.mkdir(parents=True)
    (repo / "src" / "main.psm").write_text("tree one\n")
    (repo / "std" / "core.psm").write_text("// std\n")
    (repo / "build.ums").write_text("// manifest\n")
    (repo / "tools" / "bootstrap.py").write_text(_CHAIN_BOOTSTRAP)
    for name in ("bootstrap_chain.py", "bootstrap.py", "stage0_store.py", "download.py",
                 "executable.py", "source_toolchain.py"):
        shutil.copyfile(PROJECT_ROOT / "tools" / name, tools / name)

    env = dict(os.environ, PRISMIO_CACHE_DIR=str(cache), PRISMIO_INSTALL=str(home),
               PATH="", PYTHONDONTWRITEBYTECODE="1", CHAIN_TOOLS=str(tools))

    def run(*command, **extra):
        return subprocess.run([str(c) for c in command], cwd=str(root), capture_output=True,
                              text=True, encoding="utf-8", errors="replace",
                              env=dict(env, **extra), timeout=300)

    stubs = {}
    for flavor in ("good", "old", "drift"):
        source = root / f"{flavor}.psm"
        source.write_text(_STUB_CANDIDATE.replace("@@FLAVOR@@", flavor), encoding="utf-8")
        stubs[flavor] = root / f"{flavor}{suffix}"
        found = subprocess.run([str(PRISMIO_EXE), "build", str(source), "-o", str(stubs[flavor])],
                               cwd=str(root), capture_output=True, text=True,
                               env=dict(os.environ, PRISMIO_INTERNAL_HOSTED="1"), timeout=300)
        if found.returncode != 0:
            return report([f"the stub compiler did not build: {found.stdout}{found.stderr}"])
    generation = {"STUB_GENERATION": str(stubs["good"])}

    seed = b"; the seed\n"
    digest = hashlib.sha256(seed).hexdigest()
    mirror = root / "mirror"
    mirror.mkdir()
    (mirror / f"{digest}.ll.xz").write_bytes(lzma.compress(seed))

    def pin(directory):
        (repo / "bootstrap" / "zstage.json").write_text(json.dumps({
            "seed": f"sha256:{digest}", "size": len(seed), "built_from": "0" * 40,
            "mirrors": [directory.as_uri() + "/"]}))

    def install(flavor):
        shutil.copy2(stubs[flavor], home / "bin" / f"prismio{suffix}")

    def forget(outputs=True, rejected=False):
        if rejected:
            shutil.rmtree(cache, ignore_errors=True)
        for seed_file in (cache / "stage0").glob("*.ll*"):
            seed_file.unlink()
        if outputs:
            shutil.rmtree(repo / "build", ignore_errors=True)

    def chain(*arguments):
        return run(sys.executable, tools / "bootstrap_chain.py", "--repo", repo, *arguments,
                   **generation)

    def expect(found, code, present=(), absent=(), message=""):
        text = found.stdout + found.stderr
        if (found.returncode != code or any(p not in text for p in present)
                or any(a in text for a in absent)):
            problems.append(f"{message} (exit {found.returncode}):\n{text[-6000:]}")

    # A compiler here, and a seed that could not be had: nothing is asked of the mirrors.
    pin(root / "nowhere")
    install("good")
    expect(chain(), 0, ["from the installed compiler, prismio stub-good", "was not needed"],
           ["Downloading"], "an installed compiler was not used")
    if os.name != "nt":
        (home / "bin" / "prismio").unlink()
        expect(chain(), 0, ["from an earlier gen2"], ["Downloading"],
               "this script's own gen2 was not a start")
    # --seed is the pin and nothing else.
    install("good")
    expect(chain("--seed"), 1, ["nothing here could build"], ["from the installed compiler"],
           "--seed used a local compiler")

    # One that cannot build the tree: the seed is downloaded, and the failure remembered.
    forget(rejected=True)
    pin(mirror)
    install("old")
    expect(chain(), 0, ["cannot: gen0 failed", "(downloaded)"], [],
           "a failing compiler did not fall back to the seed")
    expect(chain(), 0, ["from the pinned seed", "(cached)"], ["stub-old"],
           "the cached pin was not the first start")
    forget()
    expect(chain(), 0, ["already failed on this tree", "(downloaded)"], ["cannot:"],
           "a compiler that failed on this tree was tried again")
    (repo / "src" / "main.psm").write_text("tree two\n")
    forget()
    expect(chain(), 0, ["cannot: gen0 failed"], ["already failed"],
           "a changed tree did not try the compiler again")

    # One that builds but reaches no fixed point is not believed.
    forget(rejected=True)
    install("drift")
    expect(chain(), 0, ["no fixed point", "(downloaded)"], [], "a drifting compiler was accepted")

    # A host the checkout brought is not run; the same one, promoted here, is.
    if os.name != "nt":
        forget(rejected=True)
        pin(root / "nowhere")
        install("old")
        host = repo / ".prismio" / "build" / "release" / "prismio"
        host.parent.mkdir(parents=True)
        shutil.copy2(stubs["good"], host)
        expect(chain(), 1, ["nothing here could build"], ["project host"],
               "an unstamped project host was run")
        found = os.stat(host)
        Path(f"{host}.trusted").write_text(
            f"prismio-host-stamp 1\n{found.st_dev} {found.st_ino} {found.st_size} "
            f"{found.st_mtime_ns // 10**9} {found.st_mtime_ns % 10**9}\n")
        expect(chain(), 0, ["from the project host, prismio stub-good"], ["Downloading"],
               "a stamped project host was not used")
        # macOS can give a volume another device number under an unchanged file.
        Path(f"{host}.trusted").write_text(
            f"prismio-host-stamp 1\n{found.st_dev + 2} {found.st_ino} {found.st_size} "
            f"{found.st_mtime_ns // 10**9} {found.st_mtime_ns % 10**9}\n")
        expect(chain(), 0, ["from the project host, prismio stub-good"], ["Downloading"],
               "a project host with a changed device number was not used")

        # A tree the cached seed cannot build: tried once, then left for last.
        pin(mirror)
        fetched = run(sys.executable, "-c", "import sys; sys.path.insert(0, sys.argv[1]); "
                      "import pathlib, stage0_store as s; "
                      "s.fetch(s.load_pin(pathlib.Path(sys.argv[2])))", tools, repo)
        expect(fetched, 0, message="the seed did not fetch")
        (repo / "src" / "main.psm").write_text("tree past the seed\n")
        expect(chain(), 0, ["cannot: gen0 failed", "from the project host"], ["leaving for last"],
               "the project host did not take over from the cached seed")
        expect(chain(), 0, ["leaving for last", "from the project host"], ["cannot:"],
               "a seed that failed on this tree was tried first again")

    return report(problems)
