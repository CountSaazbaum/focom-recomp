"""Test the public download protocol entirely on loopback."""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import sys
import tempfile
from threading import Thread
import unittest
from unittest.mock import patch
from urllib.request import Request
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/portable"))
import updates


class Updates(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ, {"RECOMPLAUNCHER": "", "RECOMPLAUNCHER_DATA": "",
                                      "NO_PROXY": "127.0.0.1"})
        env.start()
        self.addCleanup(env.stop)
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.data = Path(folder.name)
        self.save = self.data / "game/save"
        self.save.parent.mkdir()
        self.save.write_bytes(b"unchanged")
        self.requests = []
        test = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                test.requests.append(self.path)
                if self.path == "/latest.json":
                    result = json.dumps(test.meta).encode()
                elif self.path == "/FoCom-Recomp-v1.1.10.0-preview-Windows-x64.zip":
                    result = test.body
                else:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header("Content-Length", str(len(result)))
                self.end_headers()
                self.wfile.write(result)

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        Thread(target=server.serve_forever, kwargs={"poll_interval": .025}, daemon=True).start()
        self.url = "http://127.0.0.1:%s" % server.server_port
        self.package()

    def package(self, extra=None):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            for name in ("FoCom-Recomp.exe", "recomplauncher.json", "LICENSE", "tools/python/python.exe",
                         "scripts/portable/prepare.py"):
                archive.writestr(name, "fixture")
            archive.writestr("VERSION", "v1.1.10.0")
            if extra:
                archive.writestr(extra, "invalid")
        self.body = data.getvalue()
        self.meta = dict(version="v1.1.10.0", bytes=len(self.body),
                         sha256=hashlib.sha256(self.body).hexdigest())

    def fetch(self):
        with patch.object(updates, "read_version", return_value="v1.1.9.9"):
            return updates.download(self.data, lambda *args: None, releases=self.url)

    def test_previous_download_and_saves_survive(self):
        target = self.fetch()
        original = target.read_bytes()
        self.assertEqual(original, self.body)
        self.body = self.body[:-1]
        with self.assertRaises(ValueError):
            self.fetch()
        self.package()
        self.meta["sha256"] = "0"*64
        with self.assertRaises(ValueError):
            self.fetch()
        for bad in ("recompdata/game/save", "tools/../game", "scripts/a:b", "local/CON"):
            self.package(bad)
            with self.assertRaises(ValueError):
                self.fetch()
        self.assertEqual(target.read_bytes(), original)
        self.assertEqual(list(target.parent.iterdir()), [target])
        self.assertEqual(self.save.read_bytes(), b"unchanged")

    def test_no_client_requests_or_downgrades(self):
        for env in ({"RECOMPLAUNCHER": "1"}, {"RECOMPLAUNCHER_DATA": str(self.data)}):
            with patch.dict(os.environ, env), self.assertRaises(ValueError):
                self.fetch()
        with self.assertRaises(ValueError):
            updates.download(self.data, lambda *args: None, releases=None)
        self.assertFalse(self.requests)
        self.meta["version"] = "v1.1.9.8"
        self.assertIsNone(self.fetch())
        self.assertEqual(self.requests, ["/latest.json"])

    def test_release_redirects_stay_on_project_and_asset_hosts(self):
        redirect = updates.ReleaseRedirect()
        def follow(source, dest):
            return redirect.redirect_request(Request(source), None, 302, "", {}, dest)
        index = updates.RELEASES + "/latest.json"
        tag = updates.PROJECT + "/releases/download/v1.1.10.0/"
        signed = "https://release-assets.githubusercontent.com/github-production-release-asset/1?sig=test"
        self.assertEqual(follow(index, tag + "latest.json").full_url, tag + "latest.json")
        for source in (tag + "latest.json", tag + "FoCom-Recomp-v1.1.10.0-preview-Windows-x64.zip"):
            self.assertEqual(follow(source, signed).full_url, signed)
        for bad in (tag + "other.json", tag.replace("focom-recomp", "other") + "latest.json",
                    signed.replace("https:", "http:"), signed.replace(".com/", ".com.example/"),
                    "https://example.com/latest.json", "https://github.com/login"):
            self.assertIsNone(follow(index, bad))
        self.assertIsNone(follow(signed, index))

    def test_default_download_pins_release_tag(self):
        requested = []
        def response(url, timeout):
            requested.append(url)
            return io.BytesIO(json.dumps(self.meta).encode() if len(requested) == 1 else self.body)
        with patch.object(updates, "build_opener") as opener, patch.object(
                updates, "read_version", return_value="v1.1.9.9"):
            opener.return_value.open.side_effect = response
            result = updates.download(self.data, lambda *args: None)
        self.assertEqual(result.read_bytes(), self.body)
        self.assertEqual(requested, [
            updates.PROJECT + "/releases/latest/download/latest.json",
            updates.PROJECT + "/releases/download/v1.1.10.0/" + result.name])


if __name__ == "__main__":
    unittest.main()
