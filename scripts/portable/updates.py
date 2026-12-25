"""Opt-in distribution of standalone updates. No network request during setup or play."""
import hashlib
import json
import os
from pathlib import Path, PureWindowsPath
import re
import tempfile
from urllib.parse import urlsplit
from urllib.request import build_opener, HTTPRedirectHandler
import zipfile

from versioning import read_version, validate

PROJECT = "https://github.com/CountSaazbaum/focom-recomp"
RELEASES = PROJECT + "/releases/latest/download"
MAX_PACKAGE = 1024**3


class ReleaseRedirect(HTTPRedirectHandler):
    """GitHub resolves 'latest' to a tag and then a signed asset URL."""
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        src, dest = urlsplit(req.full_url), urlsplit(newurl)
        if (src.scheme != "https" or src.netloc != "github.com" or
                dest.scheme != "https" or dest.fragment or req.get_method() != "GET"):
            return None
        base = re.escape(urlsplit(PROJECT).path) + r"/releases/download/v1\.1\.\d+\.\d+/"
        index = req.full_url == RELEASES + "/latest.json"
        if not index and not re.fullmatch(base + r"[^/]+", src.path):
            return None
        if dest.netloc == "github.com":
            if not index or dest.query or not re.fullmatch(base + r"latest\.json", dest.path):
                return None
        elif dest.netloc not in ("release-assets.githubusercontent.com", "objects.githubusercontent.com"):
            return None
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def number(version):
    return tuple(map(int, validate(version)[1:].split(".")))


def check_package(path, version):
    with zipfile.ZipFile(path) as archive:
        seen = set()
        size = 0
        for member in archive.infolist():
            name = member.filename
            parts = name.split("/")
            if (parts[0] not in ("tools", "scripts", "local", "src", "FoCom-Recomp.exe",
                                 "VERSION", "recomplauncher.json", "README.md", "THIRD_PARTY.md", "LICENSE")
                    or "\\" in name or ":" in name or name.casefold() in seen
                    or re.search(r'[<>"|?*\x00-\x1f]', name)
                    or any(p in ("", ".", "..") or p.endswith((" ", ".")) or
                           PureWindowsPath(p).is_reserved() for p in parts)
                    or member.external_attr >> 28 == 10):
                raise ValueError(f"Unexpected update member: {name}")
            seen.add(name.casefold())
            size += member.file_size
            if size > 3 * MAX_PACKAGE or len(seen) > 16000:
                raise ValueError("Update exceeds package limits")
        if not {"focom-recomp.exe", "version", "recomplauncher.json", "license",
                "tools/python/python.exe", "scripts/portable/prepare.py"} <= seen:
            raise ValueError("Incomplete update")
        if archive.getinfo("VERSION").file_size > 32 or archive.read("VERSION").decode("ascii").strip() != version:
            raise ValueError("Wrong update version")
        if archive.testzip() is not None:
            raise ValueError("Corrupt update")


def download(data, progress, *, releases=RELEASES):
    if os.getenv("RECOMPLAUNCHER") == "1" or os.getenv("RECOMPLAUNCHER_DATA"):
        raise ValueError("RecompLauncher manages updates for this copy")
    if not releases:
        raise ValueError("No official update location has been published")
    origin = urlsplit(releases)
    if (origin.scheme != "https" and not (origin.scheme == "http" and origin.hostname == "127.0.0.1")
            or not origin.hostname or origin.username or origin.password or origin.query or origin.fragment):
        raise ValueError("Invalid release origin")
    opener = build_opener(ReleaseRedirect())
    progress(0, "Checking for a standalone update")
    with opener.open(releases + "/latest.json", timeout=15) as response:
        payload = response.read(4097)
    if len(payload) > 4096:
        raise ValueError("Oversized update index")
    meta = json.loads(payload)
    version = validate(meta["version"])
    if number(version) <= number(read_version()):
        progress(1, "Already up to date")
        return None
    size = meta["bytes"]
    if type(size) is not int or not 0 < size <= MAX_PACKAGE or not re.fullmatch("[0-9a-f]{64}", meta["sha256"]):
        raise ValueError("Invalid update metadata")
    name = f"FoCom-Recomp-{version}-preview-Windows-x64.zip"
    # Pin the archive to the tag we checked, even if latest changes meanwhile.
    archive_root = PROJECT + "/releases/download/" + version if releases == RELEASES else releases
    directory = data / "updates"
    directory.mkdir(parents=True, exist_ok=True)
    target = directory / name
    # Keep the active binaries, game, settings, previous downloads and saves intact.
    digest = hashlib.sha256()
    with tempfile.TemporaryDirectory(dir=directory) as folder:
        path = Path(folder) / name
        with opener.open(archive_root + "/" + name, timeout=60) as response, path.open("xb") as out:
            while block := response.read(1024**2):
                if out.tell() + len(block) > size:
                    raise ValueError("Oversized download")
                digest.update(block)
                out.write(block)
                progress(.95 * out.tell() / size, "Downloading update")
        if path.stat().st_size != size or digest.hexdigest() != meta["sha256"]:
            raise ValueError("Incomplete or corrupt download")
        try:
            check_package(path, version)
        except (zipfile.BadZipFile, KeyError) as error:
            raise ValueError("Invalid update archive") from error
        path.replace(target)
    progress(1, f"Update saved to {target}")
    return target
