"""Fetch a file by URL, resuming a partial one: what setup_llvm.py and the seed store share.

The caller decides what a file has to be. `download()` checks a SHA-256 when it is given one;
the seed store checks the hash of what the file *decompresses* to, and asks for none here.
"""
import hashlib
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path


class DownloadError(Exception):
    """The file could not be fetched, or was not the file asked for."""


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def trust_failure(err: BaseException) -> bool:
    return "CERTIFICATE_VERIFY_FAILED" in str(err)


def powershell_download(url: str, dest: Path) -> bool:
    """Fetch `url` with Windows' own TLS stack; True when the file arrived.

    A fresh Windows machine has not met every root CA yet -- it installs them on
    demand, inside its own stack -- so Python's reading of the certificate store
    fails (`CERTIFICATE_VERIFY_FAILED`) for a host PowerShell reaches without a
    word. Only used after that failure, and only for downloads whose content is
    checked afterwards (a pinned SHA-256, or the installer's signature).
    """
    dest.parent.mkdir(parents=True, exist_ok=True)
    script = ("$ProgressPreference='SilentlyContinue'; "
              "[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12; "
              f"Invoke-WebRequest -Uri '{url}' -OutFile '{dest}' -UseBasicParsing")
    result = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", script],
                            stdout=sys.stderr)
    return result.returncode == 0 and dest.is_file()


def download(url: str, dest: Path, sha256: str = "", *, attempts: int = 8, stream=None,
             progress=None) -> None:
    """Fetch `url` to `dest`, resuming a partial file, and verify it against `sha256` if given.

    **A stall is a failure, not a wait.** The first attempt at this on a laptop
    stopped 60 MiB short of 1.5 GiB and sat there with the connection open;
    without a read timeout nothing ever returns. Each read waits at most 60 s,
    and a timed-out or dropped transfer resumes from the bytes already on disk.

    Progress is written to `stream` (stdout by default). With `progress`, nothing is written and
    it is called with (bytes so far, total) instead. Raises DownloadError.
    """
    stream = stream or sys.stdout

    def log(message: str, end: str = "\n") -> None:
        if progress is None:
            print(message, end=end, file=stream, flush=True)

    dest.parent.mkdir(parents=True, exist_ok=True)
    if sha256 and dest.is_file() and sha256_of(dest) == sha256:
        log(f"Using the verified {dest.name} already downloaded")
        return

    log(f"Downloading {url}")
    for attempt in range(1, attempts + 1):
        have = dest.stat().st_size if dest.is_file() else 0
        headers = {"User-Agent": "prismio-setup"}
        if have:
            headers["Range"] = f"bytes={have}-"
        try:
            req = urllib.request.Request(url, headers=headers)
            with urllib.request.urlopen(req, timeout=60) as resp:
                if have and getattr(resp, "status", None) != 206:
                    have = 0  # the server ignored the range: start over
                length = int(resp.headers.get("Content-Length") or 0)
                total = have + length
                with open(dest, "ab" if have else "wb") as out:
                    read = have
                    while True:
                        chunk = resp.read(1 << 20)
                        if not chunk:
                            break
                        out.write(chunk)
                        read += len(chunk)
                        if progress and length:
                            progress(read, total)
                        if length:
                            log(f"\r  {read * 100 // total:3d}%  {read >> 20} / {total >> 20} MiB",
                                end="")
                log("")
                # A connection closed early ends the loop like a finished one.
                if length and read < total:
                    raise ConnectionError(f"{total - read} bytes short")
            break
        except (urllib.error.URLError, TimeoutError, ConnectionError, OSError) as e:
            log("")
            if sys.platform == "win32" and trust_failure(e):
                log("  Python does not trust this machine's certificate for the host; "
                    "downloading with Windows' own stack (the SHA-256 still decides)")
                if dest.is_file():
                    dest.unlink()
                if powershell_download(url, dest):
                    break
                raise DownloadError(f"Could not download {url} with PowerShell either")
            if isinstance(e, urllib.error.HTTPError) and e.code == 416:
                break  # nothing left to fetch; the digest decides
            if isinstance(e, urllib.error.HTTPError) and e.code < 500:
                raise DownloadError(f"{url} returned {e.code}")
            if attempt == attempts:
                raise DownloadError(f"Could not download {url}: {e}")
            log(f"  interrupted ({e}); resuming, attempt {attempt + 1}")
            time.sleep(min(2 * attempt, 10))

    if sha256:
        actual = sha256_of(dest)
        if actual != sha256:
            dest.unlink()
            raise DownloadError(f"{dest.name}: SHA-256 {actual}, expected {sha256}. "
                                f"The file was deleted; run it again.")
        log(f"Verified {dest.name} (sha256 {sha256[:16]}...)")
