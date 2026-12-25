"""Check offline promotion and rollback with two prepared local versions and copied saves."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from unittest.mock import patch


def snapshot(folder):
    return {p.relative_to(folder): hashlib.sha256(p.read_bytes()).digest()
            for p in folder.rglob("*") if p.is_file()}


def check(previous, package, prepared, saves):
    previous, package, prepared, saves = (p.resolve(strict=True)
                                          for p in (previous, package, prepared, saves))
    sys.path.insert(0, str(package / "scripts/portable"))
    from build_game import promote, current

    def run(program, data, arg):
        env = dict(os.environ, RECOMPLAUNCHER="1", RECOMPLAUNCHER_DATA=str(data))
        if program == package:
            env["PATH"] = str(Path(os.environ["SystemRoot"]) / "System32")
        result = subprocess.run([program / "FoCom-Recomp.exe", arg], cwd=program,
                                env=env, capture_output=True, timeout=240, check=True)
        if arg == "--prepare":
            assert b"Using the existing build" in result.stdout

    with tempfile.TemporaryDirectory(prefix="FoCom rollback ") as folder:
        data = Path(folder) / "recompdata"
        shutil.copytree(prepared / "game", data / "game")
        shutil.copytree(previous / "recompdata/build", data / "build")
        shutil.copyfile(prepared / "ready", data / "ready")
        copied = data / "game/Resource/GameFiles"
        for index, file in enumerate(saves.glob("*.sav")):
            shutil.copyfile(file, copied / f"rollback-test-{index}.sav")
        before = snapshot(copied)
        if not before:
            raise ValueError("Provide at least one test save")
        old_build = snapshot(data / "build")
        run(previous, data, "--verify")
        assert not current(data / "build")
        assert old_build == snapshot(data / "build")
        work = data / "cache/validation"
        work.mkdir(parents=True)
        output = work / "output"
        shutil.copytree(prepared / "build", output)
        shutil.copyfile(package / "tools/playtest-debug.exe", output / "playtest-debug.exe")
        rename = Path.rename

        def fail_once(path, target):
            if target == data / "build" and path.name != "previous":
                raise PermissionError("test")
            return rename(path, target)

        with patch.object(Path, "rename", fail_once):
            try:
                promote(data / "build", output, work)
            except PermissionError as error:
                assert str(error) == "test"
            else:
                raise AssertionError("Expected promotion failure")
        assert old_build == snapshot(data / "build") and before == snapshot(copied)
        promote(data / "build", output, work)
        assert current(data / "build") and old_build == snapshot(work / "previous")
        run(package, data, "--prepare")
        run(package, data, "--verify")
        assert before == snapshot(copied)
        (data / "build").rename(work / "next")
        (work / "previous").rename(data / "build")
        run(previous, data, "--verify")
        assert old_build == snapshot(data / "build") and before == snapshot(copied)
        print(f"Upgrade, simulated failure and rollback passed with {len(before)} protected files.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("previous", "package", "prepared", "saves"):
        parser.add_argument(name, type=Path)
    check(**vars(parser.parse_args()))
