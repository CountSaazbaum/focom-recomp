"""Offline release, migration, rollback and explicit backup consent tests."""
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.request import Request
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/portable"))
import update_install as install
import update_remote as remote

OLD, NEW = "v1.1.1.0", "v1.1.2.0"


def program(version):
    files = {install.APP: b"fixture", "VERSION": version.encode(), "README.md": b"info",
             "THIRD_PARTY.md": b"credits", "LICENSE": b"terms", "recomplauncher.json": b"{}",
             "scripts/portable/prepare.py": b"setup", "src/example.h": b"source",
             "local/tools/test": b"dependency", "tools/python/python.exe": b"fixture"}
    for name in ("update_install.py", "update_remote.py", "updates.py", "versioning.py"):
        files["scripts/portable/" + name] = b"fixture"
    files["scripts/portable/contents.json"] = json.dumps(sorted(files)).encode()
    return files


def put(root, files):
    for name, body in files.items():
        path = root / name
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_bytes(body)


class Server(remote.GitHub):
    def __init__(self):
        super().__init__()
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as archive:
            for name, body in program(NEW).items():
                archive.writestr(name, body)
        self.zip = stream.getvalue()
        self.index = json.dumps(dict(version=NEW, bytes=len(self.zip),
                                     sha256=hashlib.sha256(self.zip).hexdigest())).encode()
        self.release = dict(tag_name=NEW, draft=False, prerelease=False, assets=[
            dict(id=i, name=n, size=len(b), state="uploaded", digest="sha256:" + hashlib.sha256(b).hexdigest())
            for i, n, b in [(1, "latest.json", self.index), (2, remote.package_name(NEW), self.zip)]])

    def json(self, path, optional=False):
        if path == "/git/ref/heads/main":
            return {"object": {"sha": "a" * 40}}
        if path.startswith("/compare/"):
            return {"ahead_by": 7}
        assert path == "/releases/latest"
        return self.release

    def open(self, path, binary=False):
        assert binary
        return io.BytesIO({"/releases/assets/1": self.index, "/releases/assets/2": self.zip}[path])


def verify(root, arg, log, report=None):
    assert (root / "recompdata/game/profiles/Save 1.sav").read_bytes() == b"saved"
    if arg == "--prepare":
        (root / "recompdata/build/build.json").write_bytes(b"rebuilt")


class UpdateTests(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ, RECOMPLAUNCHER="", RECOMPLAUNCHER_DATA="")
        env.start()
        self.addCleanup(env.stop)
        temp = tempfile.TemporaryDirectory(prefix="FoCom test ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        put(self.root, program(OLD))
        self.files = {"game/profiles/Save 1.sav": b"saved", "game/media-manifest.json": b"media",
                      "build/build.json": b"original", "cache/object": b"cache", "ready": b"ok",
                      "logs/old": b"log", "settings/custom": b"settings", "updates/old.zip": b"old"}
        put(self.root / install.DATA, self.files)
        (self.root / "keep.iso").write_bytes(b"user")
        self.server = Server()

    def stage(self, run=verify):
        return install.stage(self.root, NEW, self.server, lambda *args: None, run)

    def intact(self, root):
        for name, b in self.files.items():
            self.assertEqual((root / install.DATA / name).read_bytes(), b)
        self.assertEqual(install.read_version(root / "VERSION"), OLD)

    def test_release_and_commit_are_separate(self):
        self.assertEqual(self.server.check(OLD)["update"], NEW)
        self.assertIsNone(self.server.check(NEW)["update"])
        for flag in ("draft", "prerelease"):
            with patch.dict(self.server.release, {flag: True}):
                self.assertIsNone(self.server.check(OLD)["update"])
                with self.assertRaises(ValueError):
                    self.stage()
        self.server.release = None
        status = self.server.check(OLD)
        self.assertEqual(status["ahead"], 7)
        self.assertIsNone(status["update"])

    def test_external_manager_and_cdn(self):
        with patch.dict(os.environ, RECOMPLAUNCHER="1"), self.assertRaises(ValueError):
            remote.GitHub(True)
        request = Request(remote.API + "/releases/assets/1", headers={"Authorization": "Bearer placeholder"})
        redirect = remote.AssetRedirect()
        target = redirect.redirect_request(request, None, 302, "", {},
                                           "https://release-assets.githubusercontent.com/file")
        self.assertFalse(target.has_header("Authorization"))
        for bad in ("http://objects.githubusercontent.com/file", "https://example.org/file",
                    "https://github.com/login", "https://objects.githubusercontent.com@other.example/file"):
            self.assertIsNone(redirect.redirect_request(request, None, 302, "", {}, bad))

    def test_preserve_and_only_remove_after_approval(self):
        job = self.stage()
        self.intact(self.root)
        self.assertEqual(install.backups(self.root), [])
        install.switch(self.root, job, verify)
        self.intact(job / "previous")
        self.assertEqual(install.backups(self.root), [job.name])
        self.assertEqual(install.read_version(self.root / "VERSION"), NEW)
        self.assertEqual((self.root / "recompdata/build/build.json").read_bytes(), b"rebuilt")
        self.assertEqual((self.root / "keep.iso").read_bytes(), b"user")
        for name, consent in [(job.name, None), (job.name, "no"), ("../", "../")]:
            with self.assertRaises(install.UpdateError):
                install.discard(self.root, name, consent, verify)
        self.intact(job / "previous")
        def broken(*args):
            raise OSError("active verify failed")
        with self.assertRaises(OSError):
            install.discard(self.root, job.name, job.name, broken)
        self.intact(job / "previous")
        install.discard(self.root, job.name, job.name, verify)
        self.assertFalse(job.exists())
        self.assertEqual((self.root / "recompdata/game/profiles/Save 1.sav").read_bytes(), b"saved")

    def test_corruption_and_modified_files(self):
        self.server.zip = self.server.zip[:-1]
        with self.assertRaises(ValueError):
            self.stage()
        self.intact(self.root)
        (self.root / "tools/user.txt").write_bytes(b"important")
        with self.assertRaisesRegex(install.UpdateError, "CustomFiles"):
            self.stage()

    def test_failed_build_and_failed_promotion(self):
        def fail(*args):
            raise OSError("test")
        with self.assertRaises(OSError):
            self.stage(fail)
        self.intact(self.root)
        job = self.stage()
        with self.assertRaises(OSError):
            install.switch(self.root, job, fail)
        self.intact(self.root)
        self.assertFalse(install.backups(self.root))
        with self.assertRaises(install.UpdateError):
            install.discard(self.root, job.name, job.name, verify)

    def test_partial_rename_rolls_back(self):
        job = self.stage()
        rename = Path.rename
        def fail(path, dest):
            if path == job / "next/tools":
                raise OSError("in use")
            return rename(path, dest)
        with patch.object(Path, "rename", fail), self.assertRaises(OSError):
            install.switch(self.root, job, verify)
        self.intact(self.root)
        install.package_files(self.root)

    def test_new_save_blocks_switch(self):
        job = self.stage()
        put(self.root / install.DATA, {"late.sav": b"new"})
        with self.assertRaisesRegex(install.UpdateError, "Busy"):
            install.switch(self.root, job, verify)
        self.intact(self.root)

    def test_changed_backup_blocks_discard(self):
        job = self.stage()
        install.switch(self.root, job, verify)
        put(job / "previous/recompdata", {"another.sav": b"new"})
        with self.assertRaises(install.UpdateError):
            install.discard(self.root, job.name, job.name, verify)
        self.intact(job / "previous")

    def test_short_on_space(self):
        with patch.object(shutil, "disk_usage", return_value=type("Disk", (), {"free": 1})):
            with self.assertRaisesRegex(install.UpdateError, "Space"):
                self.stage()
        self.intact(self.root)

    @unittest.skipUnless(os.name == "nt", "Windows launcher")
    def test_exclusive_launcher(self):
        with install.session(self.root), self.assertRaisesRegex(install.UpdateError, "Busy"):
            with install.session(self.root):
                self.fail("concurrent launcher")


if __name__ == "__main__":
    unittest.main()
