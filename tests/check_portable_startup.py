"""Offline startup regression tests. Optional ZIP test uses a disposable NTFS copy."""
import argparse
import contextlib
import csv
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/portable"))
import prepare
import startup


class StartupTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.data = Path(temp.name) / "recompdata"
        self.game = self.data / "game"
        self.args = argparse.Namespace(data=self.data, check_only=True, play=False,
                                       launcher_monitor=0, intro=None, fps=None, audio_thread=None)
        self.errors = io.StringIO()
        redirect = contextlib.redirect_stderr(self.errors)
        redirect.__enter__()
        self.addCleanup(redirect.__exit__, None, None, None)

    def test_languages_and_desktop(self):
        with (ROOT / "scripts/portable/startup.csv").open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream, delimiter="|"))
        self.assertEqual(len({r["Key"] for r in rows}), len(rows))
        (self.data / "settings").mkdir(parents=True)
        for lang in ("de", "en", "es", "fr", "it"):
            for row in rows:
                self.assertTrue(row[lang])
                self.assertNotIn(None, row)
            (self.data / "settings/language.txt").write_text(lang, encoding="ascii")
            with patch.object(startup.ctypes, "windll", create=True) as win:
                win.user32.MessageBoxW.return_value = 1
                self.assertEqual(startup.report(self.data, 1, "Incomplete game import.", True), startup.HANDLED)
                win.user32.MessageBoxW.assert_called_once()
                self.assertIn(startup.messages(lang)["Import"], win.user32.MessageBoxW.call_args.args[1])
        self.assertIn("[Import]", (self.data / startup.LOG).read_text(encoding="utf-8"))

    def test_policy_requires_evidence(self):
        script = ROOT / "scripts/portable/launcher.ps1"
        with patch.object(startup, "marked", return_value=True), patch.object(startup, "policy") as policy:
            self.assertEqual(startup.classify("Could not verify local game files")[0], "Error")
            policy.assert_not_called()
            for rule in ("AllSigned", "Restricted", "unknown", "RemoteSigned"):
                policy.return_value = rule
                key, detail = startup.classify(f"SecurityError: File {script} ...")
                self.assertEqual(key, "Download" if rule == "RemoteSigned" else "Policy")
                self.assertNotIn(str(ROOT), detail)
            self.assertEqual(startup.classify("PSSecurityException: another script")[0], "Policy")

    def test_partial_game_is_preserved(self):
        self.game.mkdir(parents=True)
        save = self.game / "sample.sav"
        save.write_bytes(b"untouched")
        for manifest in (None, b"{", b"{}", b"null"):
            if manifest is not None:
                (self.game / prepare.MANIFEST).write_bytes(manifest)
            with self.assertRaisesRegex(ValueError, "Incomplete game import"):
                prepare.launcher(self.args)
            self.assertEqual(save.read_bytes(), b"untouched")
            self.assertFalse((self.data / "ready").exists())

    def test_game_only_resumes_without_disc_import(self):
        self.game.mkdir(parents=True)
        names = ["Focom.exe", "Focom.ini", prepare.UPDATE_RPK]
        for name in names:
            (self.game / name).parent.mkdir(exist_ok=True, parents=True)
            (self.game / name).write_bytes(b"x")
        manifest = dict(schema_version=1, edition="en", engine_sha256=prepare.UPDATE_EXE,
                        files=[dict(path=name, size=1) for name in names], discs=[{}, {}])
        (self.game / prepare.MANIFEST).write_text(json.dumps(manifest), encoding="utf-8")
        with patch.object(prepare, "ROOT", self.data.parent), patch.object(prepare, "setup") as setup:
            for name in ("tools/pwsh/pwsh.exe", "scripts/portable/launcher.ps1"):
                file = prepare.ROOT / name
                file.parent.mkdir(parents=True)
                file.touch()
            with patch.object(prepare.subprocess, "run") as run:
                prepare.launcher(self.args)
                self.assertIn("-NeedsSetup", run.call_args.args[0])
            setup.assert_not_called()
            (self.game / prepare.UPDATE_RPK).write_bytes(b"")
            with self.assertRaisesRegex(ValueError, "Incomplete game import"):
                prepare.launcher(self.args)

    def test_preserve_failure_without_log_access(self):
        self.data.write_bytes(b"file")
        self.assertEqual(startup.report(self.data, 17, f"Failure in {self.data}/example", False), 17)
        self.assertEqual(self.data.read_bytes(), b"file")
        self.assertIn("exit=17", self.errors.getvalue())
        self.assertNotIn(str(self.data), self.errors.getvalue())

    def test_release_verification_pins_version_length_and_digest(self):
        archive = self.data.with_suffix(".zip")
        archive.write_bytes(b"fixture")
        version = "v1.1.7.2"
        index = dict(bytes=7, version=version, sha256=hashlib.sha256(b"fixture").hexdigest())
        with patch.object(startup, "release_index") as fetch:
            fetch.return_value = json.dumps(index)
            self.assertTrue(startup.verify_zip(archive, version))
            fetch.assert_called_once_with(version)
            for wrong in (dict(version="v1.1.7.1"), dict(bytes=8), dict(sha256="0"*64)):
                fetch.return_value = json.dumps({**index, **wrong})
                self.assertFalse(startup.verify_zip(archive, version))
            fetch.return_value = json.dumps(index)
            archive.write_bytes(b"altered")
            self.assertFalse(startup.verify_zip(archive, version))

    def test_no_network_without_consent_or_with_managed_policy(self):
        with (patch.dict(os.environ, {"RECOMPLAUNCHER": "", "RECOMPLAUNCHER_DATA": ""}),
              patch.object(startup.ctypes, "windll", create=True) as win,
              patch.object(startup, "classify") as classify,
              patch.object(startup, "choose_zip", return_value=Path("test.zip")) as choose,
              patch.object(startup, "verify_zip") as verify):
            win.kernel32.GetUserDefaultUILanguage.return_value = 1033
            win.ole32.OleInitialize.return_value = 0
            win.user32.MessageBoxW.return_value = 7  # No
            classify.return_value = ("Download", "test")
            startup.report(self.data, 1, "test", True)
            self.assertEqual(win.user32.MessageBoxW.call_args.args[3], 0x134)
            win.user32.MessageBoxW.return_value = 6  # Yes
            startup.report(self.data, 1, "test", False)
            classify.return_value = ("Policy", "test")
            startup.report(self.data, 1, "test", True)
            self.assertEqual(win.user32.MessageBoxW.call_args.args[3], 0x10)
            choose.assert_not_called()
            verify.assert_not_called()
            classify.return_value = ("Download", "test")
            verify.side_effect = [OSError(), False, True]
            for _ in range(2):
                startup.report(self.data, 1, "test", True)
                win.shell32.SHObjectProperties.assert_not_called()
            startup.report(self.data, 1, "test", True)
            win.shell32.SHObjectProperties.assert_called_once_with(None, 2, "test.zip", None)
            self.assertEqual(win.ole32.OleUninitialize.call_count, 3)


def check_windows(archive, require_windows11):
    info = sys.getwindowsversion()
    print(f"Windows build {info.build}", flush=True)
    if require_windows11 and (info.build < 22000 or info.product_type != 1):
        raise SystemExit("Windows 11 client required for this run")
    checksum = archive.with_suffix(".zip.sha256").read_text().split()[0]
    assert hashlib.sha256(archive.read_bytes()).hexdigest() == checksum
    with tempfile.TemporaryDirectory(prefix="FoCom startup ") as temp, zipfile.ZipFile(archive) as z:
        root = Path(temp)
        z.extractall(root)
        data = root / "recompdata"
        env = dict(os.environ, NO_COLOR="1")
        for name in ("RECOMPLAUNCHER", "RECOMPLAUNCHER_DATA"):
            env.pop(name, None)
        program = root / "FoCom-Recomp.exe"

        def check(key):
            r = subprocess.run([program, "--check-only"], cwd=root, env=env, capture_output=True,
                               creationflags=subprocess.CREATE_NO_WINDOW, timeout=100)
            output = r.stderr.decode("utf-8")
            assert r.returncode == 1 and f"[{key}]" in output, output
            report = (data / startup.LOG).read_text(encoding="utf-8")
            assert f"[{key}]" in report and str(root) not in report and str(root) not in output
            print("Passed:", key, flush=True)

        ps = root / "tools/pwsh/pwsh.exe"
        policy = subprocess.check_output([ps, "-NoProfile", "-NonInteractive", "-Command",
                                          "Get-ExecutionPolicy"], env=env, text=True, timeout=60).strip()
        if policy != "RemoteSigned":
            raise SystemExit(f"Expected RemoteSigned for the Internet-zone test, found {policy}. Do not change policy.")
        check("Resume")
        script = root / "scripts/portable/launcher.ps1"
        before = script.read_bytes()
        zone = Path(str(script) + ":Zone.Identifier")
        zone.write_bytes(b"[ZoneTransfer]\r\nZoneId=3\r\n")
        check("Download")
        assert script.read_bytes() == before and b"ZoneId=3" in zone.read_bytes()
        (data / "game").mkdir()
        (data / "game/keep.sav").write_bytes(b"keep")
        check("Import")
        assert (data / "game/keep.sav").read_bytes() == b"keep"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path)
    parser.add_argument("--require-windows11", action="store_true")
    args = parser.parse_args()
    if args.require_windows11 and not args.package:
        parser.error("--require-windows11 requires --package")
    result = unittest.main(argv=[sys.argv[0]], exit=False)
    if not result.result.wasSuccessful():
        sys.exit(1)
    if args.package:
        check_windows(args.package, args.require_windows11)
