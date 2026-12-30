"""Check the staged preview and simulate an update without touching a player install."""
import argparse
import hashlib
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from threading import Thread
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/portable"))
from stage import ARTIFACT, PROGRAM, VERSION, verify_archive, verify_sources
import updates


def check_download(directory, data, expected):
    class Files(SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=directory, **kwargs)

        def do_GET(self):
            if self.path not in ("/latest.json", "/" + ARTIFACT):
                return self.send_error(404)
            super().do_GET()

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Files) as server:
        Thread(target=server.serve_forever, daemon=True).start()
        try:
            with patch.dict(os.environ, {"NO_PROXY": "127.0.0.1", "RECOMPLAUNCHER": "",
                                         "RECOMPLAUNCHER_DATA": ""}), patch.object(
                    updates, "read_version", return_value="v1.1.0.0"):
                new = updates.download(data, lambda *args: None,
                                       releases=f"http://127.0.0.1:{server.server_port}")
            assert new == data / "updates" / ARTIFACT
            with new.open("rb") as stream:
                assert hashlib.file_digest(stream, "sha256").hexdigest() == expected
        finally:
            server.shutdown()


def run(folder, args, data=None, success=True):
    env = dict(os.environ, NO_COLOR="1", PATH=str(Path(os.environ["SystemRoot"]) / "System32"))
    env.pop("RECOMPLAUNCHER", None)
    env.pop("RECOMPLAUNCHER_DATA", None)
    if data:
        env["RECOMPLAUNCHER_DATA"] = str(data)
        env["RECOMPLAUNCHER"] = "1"
    result = subprocess.run([folder / PROGRAM, *args], env=env, capture_output=True,
                            timeout=240, text=True, encoding="utf-8", errors="replace")
    if (result.returncode == 0) != success:
        raise RuntimeError(result.stdout[-500:] + result.stderr[-500:])
    return result.stdout + result.stderr


def check_package():
    path = ROOT / "local/packages" / ARTIFACT
    verify_sources()
    verify_archive(path)
    expected = path.with_suffix(".zip.sha256").read_text().split()[0]
    assert hashlib.sha256(path.read_bytes()).hexdigest() == expected
    with tempfile.TemporaryDirectory(dir=path.parent, prefix="update test ") as temp, zipfile.ZipFile(path) as archive:
        install = Path(temp)
        archive.extractall(install)
        manifest = json.loads((install / "recomplauncher.json").read_text())
        data = install / "recompdata"
        assert f"-{VERSION}-" in ARTIFACT
        assert run(install, ["--version"]).strip() == f"FoCom Recomp {VERSION}"
        assert not data.exists()
        assert "RecompLauncher manages updates" in run(install, ["--download-update"], data, False)
        assert not data.exists()
        invalid = install / "README.md"
        output = run(install, ["--prepare", "--disc1=" + str(invalid), "--disc2=" + str(invalid),
                               "--update=" + str(invalid)], success=False)
        assert "wrong-input update " in output and not (data / "ready").exists()
        protected = []
        for pattern in manifest["saves"]:
            folder = Path(pattern.replace("{data}", str(data)))
            folder.mkdir(parents=True, exist_ok=True)
            marker = folder / "test.bin"
            marker.write_bytes(b"keep")
            protected.append(marker)
        (install / "README.md").write_bytes(b"old")
        check_download(path.parent, data, expected)
        archive.extractall(install)
        assert (install / "README.md").read_bytes() == archive.read("README.md")
        assert all(marker.read_bytes() == b"keep" for marker in protected)
        assert not (data / "ready").exists()
        print("Package, standalone loopback download, client opt-out and data preservation verified.")


def check_pilot(name):
    from check_portable_protocol import expected_display
    # Only the two disposable developer test directories can be selected.
    folder = ROOT / "local" / name
    data = folder / "recompdata"
    build = data / "build/build.json"
    assert (data / "ready").exists() and build.exists()
    before = build.stat().st_mtime_ns
    output = run(folder, ["--prepare"], data)
    assert "Using the existing build" in output and build.stat().st_mtime_ns == before
    assert "Ready to play" in run(folder, ["--verify"], data)
    output = run(folder, ["--play", "--check-only", "--intro=show", "--fps=off", "--audio-thread=on"], data)
    assert re.search(r"\bDisplay\s*:\s*" + re.escape(expected_display(data)) + r"\b", output), output
    assert re.search(r"RecompVersion\s*:\s*" + re.escape(VERSION) + r"\s", output), output
    for option, expected in (("ShowFps", "False"), ("SkipIntro", "False"), ("AudioThread", "True")):
        assert re.search(option + r"\s*:\s*" + expected, output), output
    print(name, "passed build reuse, full verification and player display checks.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pilots", action="store_true", help="Also verify already prepared test builds.")
    args = parser.parse_args()
    check_package()
    if args.pilots:
        for directory in ("portable-pilot", "portable test en"):
            check_pilot(directory)
