"""Read the project only on request. Only published releases may provide executables."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import build_opener, HTTPRedirectHandler, Request

from updates import PROJECT, MAX_PACKAGE, check_package, number
from versioning import validate

API = "https://api.github.com/repos" + urlsplit(PROJECT).path


class SignInRequired(Exception):
    pass


def standalone():
    if os.getenv("RECOMPLAUNCHER") == "1" or os.getenv("RECOMPLAUNCHER_DATA"):
        raise ValueError("RecompLauncher manages this installation")


def credential():
    # Only called after a separate prompt. Never launch login UI, inspect Git
    # configs in the install directory or pass a secret on the command line.
    manager = Path(os.environ["ProgramFiles"]) / "Git/mingw64/bin/git-credential-manager.exe"
    if not manager.is_file():
        raise SignInRequired
    owner = urlsplit(PROJECT).path.split("/")[1]
    for hint in ("", "username=" + owner + "\n"):
        result = subprocess.run([manager, "get"], cwd=manager.parent, timeout=30,
                                input=("protocol=https\nhost=github.com\n" + hint + "\n").encode(),
                                capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW,
                                env=dict(os.environ, GCM_INTERACTIVE="never", GIT_TERMINAL_PROMPT="0"))
        for line in result.stdout.splitlines():
            if line.startswith(b"password=") and result.returncode == 0:
                return line.split(b"=", 1)[1].decode("ascii")
    raise SignInRequired


class AssetRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        dest = urlsplit(newurl)
        if (not req.full_url.startswith(API + "/releases/assets/") or
                dest.scheme != "https" or dest.netloc not in (
                    "release-assets.githubusercontent.com", "objects.githubusercontent.com")):
            return None
        # A fresh request never forwards GitHub credentials to the CDN.
        return Request(newurl, headers={"User-Agent": "FoCom-Recomp"})


class GitHub:
    def __init__(self, account=False):
        standalone()
        self.token = credential() if account else None
        self.opener = build_opener(AssetRedirect())

    def open(self, path, binary=False):
        headers = {"User-Agent": "FoCom-Recomp",
                   "Accept": "application/octet-stream" if binary else "application/vnd.github+json"}
        request = Request(API + path, headers=headers)
        if self.token:
            request.add_unredirected_header("Authorization", "Bearer " + self.token)
        return self.opener.open(request, timeout=90 if binary else 20)

    def json(self, path, optional=False):
        try:
            with self.open(path) as response:
                return json.loads(response.read(2**20))
        except HTTPError as error:
            if optional and error.code == 404:
                return None
            if error.code in (401, 404):
                raise SignInRequired from None
            raise

    def check(self, current):
        validate(current)
        head = self.json("/git/ref/heads/main")["object"]["sha"]
        if not re.fullmatch("[0-9a-f]{40,64}", head):
            raise ValueError("Invalid commit")
        # GitHub includes file patches on page one. Ask for metadata
        # on page two to keep the response small even for a large release.
        comparison = self.json(f"/compare/{current}...{head}?per_page=1&page=2", optional=True)
        release = self.json("/releases/latest", optional=True)
        result = dict(current=current, head=head[:10], ahead=None, update=None)
        if comparison is not None:
            result["ahead"] = int(comparison["ahead_by"])
        if release and not release["draft"] and not release["prerelease"]:
            version = validate(release["tag_name"])
            if number(version) > number(current):
                names = {a["name"] for a in release["assets"] if a["state"] == "uploaded"}
                if {"latest.json", package_name(version)} <= names:
                    result["update"] = version
                else:
                    result["incomplete"] = True
        return result

    def fetch(self, version, path, progress):
        release = self.json("/releases/latest")
        if release["draft"] or release["prerelease"] or release["tag_name"] != validate(version):
            raise ValueError("Release changed. Check again.")
        assets = {a["name"]: a for a in release["assets"] if a["state"] == "uploaded"}

        def asset(item):
            return self.open("/releases/assets/" + str(int(item["id"])), binary=True)

        index = assets["latest.json"]
        with asset(index) as response:
            raw = response.read(4097)
        if len(raw) > 4096 or len(raw) != index["size"]:
            raise ValueError("Invalid release index")
        verify_digest(index, hashlib.sha256(raw).hexdigest())
        meta = json.loads(raw)
        item = assets[package_name(version)]
        size = meta["bytes"]
        if (meta["version"] != version or type(size) is not int or
                not 0 < size <= MAX_PACKAGE or size != item["size"]):
            raise ValueError("Wrong release package")
        digest = hashlib.sha256()
        with asset(item) as response, path.open("xb") as out:
            while block := response.read(1024**2):
                if out.tell() + len(block) > size:
                    raise ValueError("Oversized download")
                digest.update(block)
                out.write(block)
                progress("Downloading", out.tell() / size)
        if path.stat().st_size != size or digest.hexdigest() != meta["sha256"]:
            raise ValueError("Incomplete or corrupt download")
        verify_digest(item, digest.hexdigest())
        check_package(path, version)


def verify_digest(item, digest):
    if item.get("digest") and item["digest"] != "sha256:" + digest:
        raise ValueError("GitHub asset digest mismatch")


def package_name(version):
    return f"FoCom-Recomp-{version}-preview-Windows-x64.zip"
