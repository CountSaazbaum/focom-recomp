"""Offline setup, update and privacy checks. No disc images or player profiles needed."""
import hashlib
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
import build_game
import native_cache
import fast_lift
import stage
import versioning


class PortableTests(unittest.TestCase):
    def setUp(self):
        base = ROOT / "local/reports"
        base.mkdir(parents=True, exist_ok=True)
        self.temp = tempfile.TemporaryDirectory(dir=base, prefix="portable test ")
        self.addCleanup(self.temp.cleanup)
        self.data = Path(self.temp.name) / "recompdata"
        self.data.mkdir()

    def test_project_version(self):
        path = self.data / "VERSION"
        path.write_text("v1.1.0.0\n", encoding="ascii")
        self.assertEqual(versioning.bump("fix", path), "v1.1.0.1")
        self.assertEqual(versioning.bump("feature", path), "v1.1.1.0")
        self.assertEqual(versioning.bump("fix", path), "v1.1.1.1")
        self.assertEqual(versioning.read_version(path), "v1.1.1.1")
        for invalid in ("v1.2.0.0", "v1.1.0", "v1.1.0.01", "v1.1.65536.0"):
            with self.assertRaises(ValueError):
                versioning.validate(invalid)
        path.write_text("v1.1.2.65535", encoding="ascii")
        with self.assertRaises(ValueError):
            versioning.bump("fix", path)
        self.assertEqual(versioning.read_version(path), "v1.1.2.65535")

    def test_disc_content_selects_edition(self):
        from cd_image import SYNC
        image = bytearray(18 * 2048)
        pvd = 16 * 2048
        image[pvd:pvd+7] = b"\x01CD001\x01"
        image[pvd+80:pvd+84] = (18).to_bytes(4, "little")
        known = {"de": {1: (18, hashlib.sha256(image).hexdigest())}}
        iso = self.data / "disc.iso"
        cue = self.data / "disc.cue"
        track = self.data / "Data Track.bin"
        iso.write_bytes(image)
        with patch.object(prepare, "LOGICAL_VOLUMES", known):
            self.assertEqual(prepare.read_disc(iso, 1)[0], "de")
            for mode in ("MODE1/2048", "MODE1/2352"):
                cue.write_text(f'rem renamed\nfile "Data Track.bin" binary\n'
                               f'track 01 {mode}\nindex 01 00:00:00\n', encoding="utf-8-sig")
                data = image + bytes(2048)
                if mode == "MODE1/2352":
                    data = b"".join(SYNC + b"\0\0\0\1" + data[i:i+2048] + bytes(288)
                                    for i in range(0, len(data), 2048))
                track.write_bytes(data)
                self.assertEqual(prepare.read_disc(cue, 1)[0], "de")
                corrupt = bytearray(data)
                corrupt[32] ^= 1
                track.write_bytes(corrupt)
                with self.assertRaises(ValueError):
                    prepare.read_disc(cue, 1)
            iso.write_bytes(image + b"x" * 2048)
            with self.assertRaises(ValueError):
                prepare.read_disc(iso, 1)
            cue.write_text('FILE "../outside.bin" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00')
            with self.assertRaises(ValueError):
                prepare.read_disc(cue, 1)

    def test_mixed_editions_stop_before_import(self):
        wrong = self.data / "disc.iso"
        with patch.object(prepare, "read_disc", side_effect=[("de", {}), ("en", {})]), \
                patch.object(prepare, "update_files", return_value={
                    "Common/Resource/Focom.exe": b"test", "Common/" + prepare.UPDATE_RPK: b"patch"}), \
                patch.object(prepare, "UPDATE_EXE", hashlib.sha256(b"test").hexdigest()), \
                patch.object(prepare, "UPDATE_RPK_SHA", hashlib.sha256(b"patch").hexdigest()):
            wrong.write_bytes(bytes(4500983))
            with self.assertRaisesRegex(prepare.WrongInput, "wrong-input disc2"):
                prepare.import_media(self.data, wrong, wrong, wrong)
        self.assertFalse((self.data / "game").exists())

    def fake_build(self, work, value):
        output = work / "output"
        output.mkdir(parents=True)
        for name in (*build_game.PRODUCTS, "focom.map"):
            (output / name).write_bytes(value)
        return output

    def test_move_only_rewrites_derived_paths(self):
        game = self.data / "game"
        game.mkdir()
        record = {"files": [{"path": "Focom.ini"}]}
        save = game / "save.sav"
        save.write_bytes(b"keep")
        prepare.configure(game, record)
        old = (game / "Focom.ini").read_bytes()
        moved = game.rename(self.data / "moved game")
        prepare.configure(moved, record)
        self.assertNotEqual(old, (moved / "Focom.ini").read_bytes())
        self.assertEqual((moved / "save.sav").read_bytes(), b"keep")
        self.assertEqual(record["files"][0]["sha256"], build_game.sha(moved / "Focom.ini"))

    def test_build_reuse_failure_recovery_and_version_change(self):
        target = self.data / "build"
        prefs = self.data / "settings/launcher.json"
        prefs.parent.mkdir()
        prefs.write_bytes(b"preserve")
        first = self.data / "cache/build-first"
        build_game.promote(target, self.fake_build(first, b"first"), first)
        self.assertTrue(build_game.current(target))
        with patch.object(build_game, "compile_native") as compile_native:
            build_game.build(self.data, None, lambda *args: None)
            compile_native.assert_not_called()
        second = self.data / "cache/build-second"
        output = self.fake_build(second, b"second")
        old_rename = Path.rename

        def simulate_interrupted_promotion(path, new):
            if new == target and path.parent == self.data:
                raise OSError("promotion interrupted")
            return old_rename(path, new)

        with patch.object(Path, "rename", simulate_interrupted_promotion):
            with self.assertRaises(OSError):
                build_game.promote(target, output, second)
        self.assertTrue(build_game.current(target))
        self.assertEqual((target / "focom.exe").read_bytes(), b"first")
        self.assertEqual(list(self.data.glob(".focom-import-*")), [])
        with patch.object(build_game, "sha", side_effect=PermissionError):
            with self.assertRaisesRegex(ValueError, "folder permissions"):
                build_game.current(target)
        with patch.object(build_game, "BUILD_VERSION", "updated-runtime"):
            self.assertFalse(build_game.current(target))
            third = self.data / "cache/build-third"
            build_game.promote(target, self.fake_build(third, b"third"), third)
            self.assertTrue(build_game.current(target))
            self.assertEqual(prefs.read_bytes(), b"preserve")
            self.assertEqual((third / "previous/focom.exe").read_bytes(), b"first")
            (target / "focom.exe").write_bytes(b"changed")
            self.assertFalse(build_game.current(target))

    def test_incremental_dependencies_and_object_integrity(self):
        work = self.data / "build with spaces"
        compiler = self.data / "kit/bin/clang.exe"
        compiler.parent.mkdir(parents=True)
        compiler.write_bytes(b"compiler")
        work.mkdir()
        source = work / "recomp_dispatch.c"
        header = work / "required.h"
        other = work / "unused.h"
        obj = source.with_suffix(".obj")
        deps = source.with_suffix(".d")
        source.write_bytes(b"example")
        header.write_bytes(b"original")
        other.write_bytes(b"unrelated")
        obj.write_bytes(b"object")
        deps.write_text("unit: " + source.as_posix().replace(" ", "\\ ") + " \\\n " +
                        header.as_posix().replace(" ", "\\ "), encoding="utf-8")
        cache = self.data / "cache"
        base = native_cache.Units(work, compiler, [work], ["-O2"])
        names = base.dependencies(source, deps)
        self.assertEqual(names, ("work/required.h",))
        base.record(source, obj, [], names)
        base.plan("original", [obj.name])
        base.save(cache, work)
        checksum = native_cache.digest(work / "objects.json")

        def reopen(flag="-O2"):
            units = native_cache.Units(work, compiler, [work], [flag])
            units.use(cache, [], checksum)
            return units

        other.write_bytes(b"no dependency")
        self.assertTrue(reopen().restore(source, obj, []))
        self.assertEqual(reopen().restore_guests(work, "original"), [obj.name])
        with self.assertRaises(native_cache.CacheMiss):
            reopen().restore_guests(work, "different optimizer")
        self.assertFalse(reopen("-O1").restore(source, obj, []))
        self.assertFalse(reopen().restore(source, obj, ["-DTEST"]))
        header.write_bytes(b"changed")
        self.assertFalse(reopen().restore(source, obj, []))
        with self.assertRaises(native_cache.CacheMiss):
            reopen().restore_guests(work, "original")
        header.write_bytes(b"original")
        source.write_bytes(b"edited")
        self.assertFalse(reopen().restore(source, obj, []))
        source.write_bytes(b"example")
        (cache / obj.name).write_bytes(b"damaged")
        self.assertFalse(reopen().restore(source, obj, []))
        with self.assertRaises(native_cache.CacheMiss):
            reopen().restore_guests(work, "original")
        (cache / obj.name).write_bytes(b"object")
        (cache / "objects.json").write_bytes(b"{}")
        self.assertFalse(reopen().restore(source, obj, []))

    def test_partial_translation_recovery(self):
        old = self.data / "old"
        old.mkdir()
        (old / "recomp_0000.c").write_bytes(b"valid")
        (old / "recomp_0001.c").write_bytes(b"invalid")
        expected = hashlib.sha256(b"valid").hexdigest()
        with patch.dict(fast_lift.PROFILE, generated={
                "recomp_0000.c": expected, "recomp_0001.c": expected, "recomp_0002.c": expected}):
            self.assertEqual(fast_lift.restore_chunks(self.data, [old]), 1)
        self.assertEqual((self.data / "recomp_0000.c").read_bytes(), b"valid")
        self.assertFalse((self.data / "recomp_0001.c").exists())

    def test_force_bypasses_cache_and_failed_build_preserves_game(self):
        target = self.data / "build"
        work = self.data / "cache/build-first"
        output = self.fake_build(work, b"previous")
        (output / "objects.json").write_bytes(b"{}")
        build_game.promote(target, output, work)
        with patch.object(build_game, "compile_native", side_effect=ValueError("test")) as compile_native:
            with self.assertRaisesRegex(ValueError, "test"):
                build_game.build(self.data, None, lambda *args: None, force=True)
            self.assertTrue(compile_native.call_args.kwargs["force"])
            self.assertFalse(compile_native.call_args.kwargs["quick"])
            self.assertIsNone(compile_native.call_args.kwargs["previous"])
        self.assertTrue(build_game.current(target))

    def test_manifest(self):
        manifest = json.loads((ROOT / "recomplauncher.json").read_text())
        self.assertEqual([i["id"] for i in manifest["inputs"]], ["disc1", "disc2", "update"])
        self.assertTrue(manifest["prepare"]["keeps_copy"])
        self.assertEqual(manifest["start"]["args"], ["--play"])
        for section in ("prepare", "start"):
            self.assertEqual(manifest[section]["program"], [stage.PROGRAM])
        for item in manifest["inputs"] + manifest["settings"]:
            self.assertTrue(item["help"])
        for item in manifest["saves"] + manifest["prepare"]["done"]:
            self.assertTrue(item.startswith("{data}/"))
        for disc in manifest["inputs"][:2]:
            self.assertIn("iso9660", disc["check"])

    def test_lock(self):
        with prepare.lock(self.data):
            with self.assertRaises(ValueError):
                with prepare.lock(self.data):
                    self.fail("A concurrent installer obtained a lock")

    def test_setup_errors_keep_existing_build(self):
        ready = self.data / "ready"
        ready.write_bytes(b"previous")
        inp = self.data / "fake input.iso"
        inp.write_bytes(b"invalid")
        result = subprocess.run([sys.executable, "-I", "-B", prepare.__file__, "--prepare",
                                 "--disc1=" + str(inp), "--disc2=" + str(inp), "--update=" + str(inp)],
                                capture_output=True, env=dict(os.environ, RECOMPLAUNCHER_DATA=str(self.data)))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"wrong-input update ", result.stderr)
        self.assertEqual(ready.read_bytes(), b"previous")
        self.assertFalse((self.data / "game").exists())

    def test_package_guards(self):
        for content in [b"Z:" + b"/Users/Example/private", b"\x00", b"void sub_" + b"00112233(void) {"]:
            with self.assertRaises(ValueError):
                stage.check_payload("example.c", content)
        invalid = self.data / "invalid.zip"
        with zipfile.ZipFile(invalid, "w") as archive:
            archive.writestr("recompdata/game/disc.iso", b"invalid")
        with patch.object(stage, "allowed", return_value={stage.PROGRAM}):
            with self.assertRaises(ValueError):
                stage.verify_archive(invalid)


if __name__ == "__main__":
    unittest.main()
