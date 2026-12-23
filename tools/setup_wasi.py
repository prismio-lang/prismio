#!/usr/bin/env python3
"""Provision what `--target wasm32-wasip3` needs into third_party/wasi.

A release carries these, so that building a WASI program needs nothing installed:
wasi-libc and compiler-rt's builtins (from wasi-sdk), and `wasm-component-ld`
(which wraps a linked module as a component). `wasm-ld` comes from the pinned
LLVM (tools/setup_llvm.py). Each download is one exact release, checked against
the SHA-256 recorded below. tools/package.py takes the result as `--wasi`.

    third_party/wasi/sysroot/include, sysroot/lib/wasm32-wasip3
    third_party/wasi/builtins.a
    third_party/wasi/bin/wasm-component-ld

Usage:
    python tools/setup_wasi.py            # download, verify, prepare (idempotent)
    python tools/setup_wasi.py --check    # report what is there, change nothing
    python tools/setup_wasi.py --force    # prepare again
"""

from __future__ import annotations

import argparse
import platform
import shutil
import sys
import tarfile
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from download import DownloadError, download  # noqa: E402

REPO = Path(__file__).resolve().parent.parent
DEST = REPO / "third_party" / "wasi"
CACHE = REPO / "third_party" / ".downloads"
TRIPLE = "wasm32-wasip3"

SDK = "https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-35/"
SYSROOT = ("wasi-sysroot-35.0+m.tar.gz",
           "44eae14c5093874a6f1166107a78ee07422dfd054ba9be3d13763852eab2b3e5")
BUILTINS = ("libclang_rt-35.0+m.tar.gz",
            "3c0d73943ef0404621f9ed15fde5d954f3b984c594bf8e8ba30c15633501fd85")

LINKER_VERSION = "v0.5.31"
LINKER = f"https://github.com/bytecodealliance/wasm-component-ld/releases/download/{LINKER_VERSION}/"
LINKERS = {
    "aarch64-macos": ("tar.gz", "67657eaf18f10dc8971acbfdeca32d0b22607e7702817e0f0628e80e5cd26a54"),
    "x86_64-macos": ("tar.gz", "47937e70d8179db18021aa229e7f95eb40bf1f79f0a56bb8187c9c6af070787a"),
    "aarch64-linux": ("tar.gz", "d137ce38db694da31076deecd77670b4606bcc7c714b6b0ebe52abdcc14accef"),
    "x86_64-linux": ("tar.gz", "354e5ae28d11841334db2be71c3859347fdc1099d7546a6773d6ed6db0e2bf5b"),
    "aarch64-windows": ("zip", "6176404c60efa4ce66bfb4fd0d7aca01044fd7e56cd8ae286c31fd92ec9101a6"),
    "x86_64-windows": ("zip", "8ac841bcd587aba34fe299675a1a7fa8d5d683ee73d25c7323589b7b8de5ef27"),
}

EXE = ".exe" if platform.system() == "Windows" else ""


def host() -> str:
    machine = platform.machine().lower()
    arch = {"arm64": "aarch64", "aarch64": "aarch64", "x86_64": "x86_64", "amd64": "x86_64"}.get(machine)
    system = {"Darwin": "macos", "Linux": "linux", "Windows": "windows"}.get(platform.system())
    if not arch or not system:
        sys.exit(f"setup_wasi: no wasm-component-ld release for {platform.system()} {machine}")
    return f"{arch}-{system}"


def wanted() -> list:
    return [DEST / "sysroot" / "lib" / TRIPLE / "libc.a",
            DEST / "sysroot" / "lib" / TRIPLE / "crt1-command.o",
            DEST / "sysroot" / "include" / "stdio.h",
            DEST / "builtins.a",
            DEST / "bin" / ("wasm-component-ld" + EXE)]


def extract(archive: Path, keep, out) -> int:
    """Each file `keep` names a destination for (under `out`), from a .tar.gz or a .zip."""
    count = 0

    def put(name: str, data: bytes) -> None:
        nonlocal count
        relative = keep(name)
        if relative is None:
            return
        target = out / relative
        if ".." in Path(relative).parts:
            sys.exit(f"setup_wasi: {archive.name} names a path outside it: {name}")
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        count += 1

    if archive.name.endswith(".zip"):
        with zipfile.ZipFile(archive) as z:
            for name in z.namelist():
                if not name.endswith("/"):
                    put(name, z.read(name))
    else:
        with tarfile.open(archive) as t:
            for member in t:
                if member.isfile():
                    put(member.name, t.extractfile(member).read())
    return count


def fetch(url: str, name: str, sha256: str) -> Path:
    path = CACHE / name
    download(url + name, path, sha256)
    return path


def sysroot_file(name: str):
    # wasi-sysroot-<version>/include/... holds the headers every target shares, with what
    # differs under include/<triple>/; lib/<triple>/ holds the libraries.
    parts = name.split("/")[1:]
    if len(parts) > 1 and parts[0] == "include":
        other_target = parts[1].startswith("wasm32-") and parts[1] != TRIPLE
        return None if other_target or parts[1] == "c++" else "/".join(parts)
    if len(parts) == 3 and parts[0] == "lib" and parts[1] == TRIPLE and parts[2] in ("libc.a", "crt1-command.o"):
        return "/".join(parts)
    return None


def builtins_file(name: str):
    ours = "wasip3" in name and name.endswith("libclang_rt.builtins.a")
    return "builtins.a" if ours else None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    missing = [p for p in wanted() if not p.is_file()]
    if args.check:
        print("third_party/wasi is ready" if not missing else
              "third_party/wasi lacks: " + ", ".join(str(p.relative_to(DEST)) for p in missing))
        return 1 if missing else 0
    if not missing and not args.force:
        print("third_party/wasi is ready")
        return 0

    kind, digest = LINKERS[host()]
    linker = f"wasm-component-ld-{LINKER_VERSION}-{host()}.{kind}"
    try:
        sysroot = fetch(SDK, *SYSROOT)
        builtins = fetch(SDK, *BUILTINS)
        component = fetch(LINKER, linker, digest)
    except DownloadError as error:
        sys.exit(f"setup_wasi: {error}")

    shutil.rmtree(DEST, ignore_errors=True)
    extract(sysroot, sysroot_file, DEST / "sysroot")
    extract(builtins, builtins_file, DEST)
    extract(component, lambda n: n.split("/")[-1] if n.split("/")[-1] == "wasm-component-ld" + EXE else None,
            DEST / "bin")
    missing = [p for p in wanted() if not p.is_file()]
    if missing:
        sys.exit("setup_wasi: the downloads did not provide: "
                 + ", ".join(str(p.relative_to(DEST)) for p in missing))
    (DEST / "bin" / ("wasm-component-ld" + EXE)).chmod(0o755)
    print(f"third_party/wasi is ready ({DEST})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
