"""The bootstrap seed's store: the pin in git, the bytes on mirrors, one cache per user.

`bootstrap/zstage.json` names the seed by the SHA-256 of its IR. A mirror serves it as
`<mirror><hex>.ll.xz`, and a download is accepted only if it *decompresses* to bytes of the
pinned size and hash. So any mirror is as trustworthy as any other, a dead one costs a retry,
and the pin does not depend on which liblzma compressed the file.

The cache is `~/.cache/prismio/stage0/` (`%LOCALAPPDATA%\\prismio\\stage0` on Windows,
`$PRISMIO_CACHE_DIR/stage0` when that is set), shared by every checkout. A file gets its
`<hex>.ll` name there only after the check.

Publishing (`publish`) knows three kinds of mirror: the R2 bucket behind
`bootstrap.prismio.org` (stdlib SigV4; `PRISMIO_STAGE0_R2_ACCOUNT`, `_ACCESS_KEY`,
`_SECRET`), a GitHub release's download URL (`gh release upload`), and a `file://` directory.
Nothing published is ever overwritten.

The R2 domain must accept TLS 1.2: the macOS system Python (3.9, LibreSSL) has no TLS 1.3.
"""
import datetime
import hashlib
import hmac
import json
import lzma
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

from download import DownloadError, download

PIN = Path("bootstrap") / "zstage.json"
DEFAULT_MIRRORS = (
    "https://bootstrap.prismio.org/seed/",
    "https://github.com/prismio-lang/prismio-bootstrap/releases/download/seeds/",
)
R2_PUBLIC_HOST = "bootstrap.prismio.org"
R2_BUCKET = "prismio-bootstrap"
R2_VARIABLES = ("PRISMIO_STAGE0_R2_ACCOUNT", "PRISMIO_STAGE0_R2_ACCESS_KEY",
                "PRISMIO_STAGE0_R2_SECRET")
GITHUB_RELEASE = re.compile(r"^https://github\.com/([^/]+/[^/]+)/releases/download/([^/]+)/$")


class StoreError(Exception):
    pass


class WrongContent(StoreError):
    """A mirror answered with a file that is not the pinned seed."""


def say(message: str) -> None:
    # Progress goes to stderr: `fetch` prints one path on stdout.
    print(message, file=sys.stderr, flush=True)


# ----- the pin -------------------------------------------------------------------------

class Pin:
    def __init__(self, digest: str, size: int, built_from: str, cut: str, host: str, mirrors):
        self.digest, self.size, self.built_from = digest, size, built_from
        self.cut, self.host, self.mirrors = cut, host, list(mirrors)

    @property
    def asset(self) -> str:
        return f"{self.digest}.ll.xz"

    def url(self, mirror: str) -> str:
        return mirror.rstrip("/") + "/" + self.asset

    def text(self) -> str:
        return json.dumps({"seed": f"sha256:{self.digest}", "size": self.size,
                           "built_from": self.built_from, "cut": self.cut, "host": self.host,
                           "mirrors": self.mirrors}, indent=2) + "\n"


def load_pin(repo: Path) -> Pin:
    path = repo / PIN
    if not path.is_file():
        raise StoreError(f"no {PIN.as_posix()} in {repo}: cut one with `prismio seed`")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        found = re.fullmatch(r"sha256:([0-9a-f]{64})", data["seed"])
        size, mirrors = data["size"], data["mirrors"]
        if (not found or not isinstance(size, int) or size <= 0 or not mirrors
                or not all(isinstance(m, str) for m in mirrors)
                or not re.fullmatch(r"[0-9a-f]{7,40}", data["built_from"])):
            raise ValueError("a field has the wrong shape")
        return Pin(found.group(1), size, data["built_from"], data.get("cut", ""),
                   data.get("host", ""), mirrors)
    except (ValueError, KeyError, TypeError) as err:
        raise StoreError(f"{PIN.as_posix()} is not a seed pin: {err}")


def write_pin(repo: Path, pin: Pin) -> Path:
    path = repo / PIN
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_bytes(pin.text().encode("utf-8"))
    os.replace(temporary, path)
    return path


# ----- the cache -----------------------------------------------------------------------

def cache_root() -> Path:
    override = os.environ.get("PRISMIO_CACHE_DIR")
    if override:
        return Path(override).resolve() / "stage0"
    if os.name == "nt" and os.environ.get("LOCALAPPDATA"):
        return Path(os.environ["LOCALAPPDATA"]) / "prismio" / "stage0"
    return Path.home() / ".cache" / "prismio" / "stage0"


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def cached(pin: Pin) -> "Path | None":
    """The cached seed, re-hashed: a file someone edited in the cache is not the seed."""
    path = cache_root() / f"{pin.digest}.ll"
    if path.is_file() and path.stat().st_size == pin.size and sha256_file(path) == pin.digest:
        return path
    return None


def _temporary(directory: Path) -> Path:
    handle, name = tempfile.mkstemp(prefix=".tmp-", dir=str(directory))
    os.close(handle)
    return Path(name)


def unpack(packed: Path, pin: Pin, into: Path) -> Path:
    """Decompress `packed` to `into/<hex>.ll`, only if the result is the pinned seed."""
    into.mkdir(parents=True, exist_ok=True)
    temporary = _temporary(into)
    try:
        digest, total = hashlib.sha256(), 0
        try:
            with lzma.open(packed, "rb") as source, open(temporary, "wb") as out:
                while True:
                    chunk = source.read(1 << 20)
                    if not chunk:
                        break
                    total += len(chunk)
                    if total > pin.size:  # before it fills a disk
                        raise WrongContent(f"decompresses to more than the pinned {pin.size} bytes")
                    digest.update(chunk)
                    out.write(chunk)
        except (lzma.LZMAError, EOFError) as err:
            raise WrongContent(f"not a complete xz file: {err}")
        if total != pin.size or digest.hexdigest() != pin.digest:
            raise WrongContent(f"is {total} bytes with SHA-256 {digest.hexdigest()}, not the pin")
        target = into / f"{pin.digest}.ll"
        os.replace(temporary, target)
        return target
    finally:
        if temporary.exists():
            temporary.unlink()


def pack(data: bytes, target: Path) -> None:
    temporary = _temporary(target.parent)
    temporary.write_bytes(lzma.compress(data, preset=9 | lzma.PRESET_EXTREME))
    os.replace(temporary, target)


def store(data: bytes) -> tuple:
    """Put freshly cut IR in the cache, as `<hex>.ll` and `<hex>.ll.xz`; (hex, size)."""
    root = cache_root()
    root.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256(data).hexdigest()
    pack(data, root / f"{digest}.ll.xz")
    temporary = _temporary(root)
    temporary.write_bytes(data)
    os.replace(temporary, root / f"{digest}.ll")
    return digest, len(data)


# ----- mirrors -------------------------------------------------------------------------

def pull(pin: Pin, mirror: str, into: Path) -> Path:
    """Download from one mirror and unpack into `into`; the checked `.ll`.

    The compressed file is kept beside it only when it passed."""
    into.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix=".fetch-", dir=str(into)))
    try:
        packed = scratch / pin.asset
        try:
            download(pin.url(mirror), packed, attempts=2, stream=sys.stderr)
        except DownloadError as err:
            raise StoreError(str(err))
        found = unpack(packed, pin, into)
        os.replace(packed, into / pin.asset)
        return found
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def serves(pin: Pin, mirror: str) -> tuple:
    """(whether `mirror` serves the pinned seed right now, why not). Nothing is cached."""
    with tempfile.TemporaryDirectory(prefix="prismio-seed-check-") as scratch:
        try:
            pull(pin, mirror, Path(scratch))
        except (StoreError, OSError) as err:
            return False, str(err)
    return True, ""


def fetch(pin: Pin) -> Path:
    """The pinned seed in the cache, downloading it from the first mirror that has it."""
    found = cached(pin)
    if found:
        return found
    reasons = []
    for mirror in pin.mirrors:
        try:
            return pull(pin, mirror, cache_root())
        except (StoreError, OSError) as err:
            say(f"  {mirror}: {err}")
            reasons.append(f"  {mirror}: {err}")
    raise StoreError(f"no mirror serves seed {pin.digest[:16]}:\n" + "\n".join(reasons))


# ----- publishing ----------------------------------------------------------------------

def sigv4(method: str, url: str, headers: dict, payload_sha: str, access: str, secret: str,
          region: str, service: str, now: datetime.datetime) -> dict:
    """`headers` plus the AWS Signature Version 4 ones. The URL's path must be encoded."""
    parts = urllib.parse.urlsplit(url)
    stamp = now.strftime("%Y%m%dT%H%M%SZ")
    day = stamp[:8]
    signed = dict(headers)
    signed.update({"host": parts.netloc, "x-amz-content-sha256": payload_sha, "x-amz-date": stamp})
    canonical = sorted((k.lower(), " ".join(str(v).split())) for k, v in signed.items())
    names = ";".join(k for k, _ in canonical)
    request = "\n".join([method, parts.path or "/", parts.query,
                         "".join(f"{k}:{v}\n" for k, v in canonical), names, payload_sha])
    scope = f"{day}/{region}/{service}/aws4_request"
    to_sign = "\n".join(["AWS4-HMAC-SHA256", stamp, scope,
                         hashlib.sha256(request.encode()).hexdigest()])
    key = f"AWS4{secret}".encode()
    for part in (day, region, service, "aws4_request"):
        key = hmac.new(key, part.encode(), hashlib.sha256).digest()
    signature = hmac.new(key, to_sign.encode(), hashlib.sha256).hexdigest()
    signed["Authorization"] = (f"AWS4-HMAC-SHA256 Credential={access}/{scope}, "
                               f"SignedHeaders={names}, Signature={signature}")
    return signed


def r2_missing() -> list:
    return [name for name in R2_VARIABLES if not os.environ.get(name)]


def _r2_request(method: str, key: str, body: bytes = b"", extra=None) -> int:
    """One signed request to the bucket; the HTTP status."""
    account, access, secret = (os.environ[name] for name in R2_VARIABLES)
    # The endpoint override is for testing against a local server.
    endpoint = os.environ.get("PRISMIO_STAGE0_R2_ENDPOINT",
                              f"https://{account}.r2.cloudflarestorage.com")
    url = f"{endpoint.rstrip('/')}/{R2_BUCKET}/{urllib.parse.quote(key)}"
    headers = sigv4(method, url, dict(extra or {}), hashlib.sha256(body).hexdigest(),
                    access, secret, "auto", "s3",
                    datetime.datetime.now(datetime.timezone.utc))
    headers["User-Agent"] = "prismio-seed"
    request = urllib.request.Request(url, data=body if method == "PUT" else None,
                                     headers=headers, method=method)
    try:
        with urllib.request.urlopen(request, timeout=120) as response:
            return response.status
    except urllib.error.HTTPError as err:
        if method == "HEAD" and err.code == 404:
            return 404
        detail = err.read().decode("utf-8", "replace")[:500]
        raise StoreError(f"R2 {method} {key} returned {err.code} {detail}".rstrip())
    except (urllib.error.URLError, OSError) as err:
        raise StoreError(f"R2 {method} {key}: {err}")


def _read_back(pin: Pin, mirror: str) -> None:
    reason = ""
    for attempt in range(4):
        ok, reason = serves(pin, mirror)
        if ok:
            return
        if attempt < 3:
            time.sleep(5 * (attempt + 1))
    raise StoreError(f"uploaded, but reading it back failed: {reason}")


def _refuse_other_content(pin: Pin, mirror: str) -> bool:
    """True when `mirror` already serves the pin; an error when it serves something else."""
    with tempfile.TemporaryDirectory(prefix="prismio-seed-check-") as scratch:
        try:
            pull(pin, mirror, Path(scratch))
            return True
        except WrongContent as err:
            raise StoreError(f"already serves another file under this name, which {err}. "
                             "Nothing is overwritten.")
        except (StoreError, OSError):
            return False


def publish_one(pin: Pin, mirror: str, packed: Path) -> tuple:
    """Upload to one mirror and read it back: ("served" | "uploaded" | "skipped", detail)."""
    parts = urllib.parse.urlsplit(mirror)
    release = GITHUB_RELEASE.match(mirror.rstrip("/") + "/")
    if parts.scheme == "file":
        if _refuse_other_content(pin, mirror):
            return "served", "already there"
        directory = Path(urllib.request.url2pathname(parts.path))
        directory.mkdir(parents=True, exist_ok=True)
        temporary = _temporary(directory)
        shutil.copyfile(packed, temporary)
        os.replace(temporary, directory / pin.asset)
    elif release:
        if _refuse_other_content(pin, mirror):
            return "served", "already there"
        repository, tag = release.groups()
        if not shutil.which("gh"):
            return "skipped", "the GitHub CLI (gh) is not installed"
        found = subprocess.run(["gh", "release", "upload", tag, str(packed), "--repo", repository],
                               capture_output=True, text=True, encoding="utf-8", errors="replace")
        if found.returncode != 0:
            raise StoreError(f"gh release upload to {repository} `{tag}` failed: "
                             f"{(found.stderr or found.stdout).strip()}")
    elif parts.hostname == R2_PUBLIC_HOST:
        missing = r2_missing()
        if missing:
            return "skipped", f"set {', '.join(missing)}"
        key = parts.path.strip("/") + "/" + pin.asset if parts.path.strip("/") else pin.asset
        # Asked of the bucket, not of the public name: the edge would remember a 404.
        if _r2_request("HEAD", key) != 404:
            ok, reason = serves(pin, mirror)
            if not ok:
                raise StoreError(f"the bucket has {key} but the mirror does not serve it: {reason}")
            return "served", "already there"
        _r2_request("PUT", key, packed.read_bytes(),
                    {"content-type": "application/x-xz", "if-none-match": "*"})
    else:
        return "skipped", "no way to upload to this kind of mirror"
    _read_back(pin, mirror)
    return "uploaded", "read back and checked"


def publish(pin: Pin) -> list:
    """Upload the cached pin to every mirror: (mirror, state, detail) per mirror."""
    source = cached(pin)
    if not source:
        raise StoreError("the pinned seed is not in this machine's cache; publish from the "
                         "machine that cut it, or `prismio seed fetch` it first")
    packed = source.with_name(pin.asset)
    if packed.is_file():
        with tempfile.TemporaryDirectory(prefix="prismio-seed-publish-") as scratch:
            try:
                unpack(packed, pin, Path(scratch))
            except WrongContent:
                pack(source.read_bytes(), packed)
    else:
        pack(source.read_bytes(), packed)
    results = []
    for mirror in pin.mirrors:
        try:
            state, detail = publish_one(pin, mirror, packed)
        except (StoreError, OSError) as err:
            state, detail = "failed", str(err)
        results.append((mirror, state, detail))
    return results
