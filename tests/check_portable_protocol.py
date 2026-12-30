"""Exercise an extracted package as an SDK subprocess, without opening a game window."""
import argparse
import hashlib
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import time


def expected_display(data):
    """Resolve the player's saved ID independently of the launcher scripts."""
    prefs = data / "settings/launcher.json"
    saved = json.loads(prefs.read_text(encoding="utf-8-sig")).get("PlaytestMonitor") if prefs.exists() else None
    command = ("Add-Type -AssemblyName System.Windows.Forms; "
               "[Windows.Forms.Screen]::PrimaryScreen.DeviceName; "
               "[Windows.Forms.Screen]::AllScreens.DeviceName")
    shell = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    primary, *screens = subprocess.check_output(
        [shell, "-NoProfile", "-NonInteractive", "-Command", command],
        text=True, timeout=30).splitlines()
    target = rf"\\.\DISPLAY{saved}"
    return target if target in screens else primary


def test(package, data, media=None):
    package, data = package.resolve(), data.resolve()
    manifest = json.loads((package / "recomplauncher.json").read_text(encoding="utf-8"))
    version = (package / "VERSION").read_text(encoding="ascii").strip()
    if not (data / "ready").is_file() or not (data / "build/build.json").is_file():
        raise ValueError("This test needs a prepared, disposable local installation")
    env = dict(os.environ, PATH=str(Path(os.environ["SystemRoot"]) / "System32"),
               RECOMPLAUNCHER="1", RECOMPLAUNCHER_DATA=str(data), NO_COLOR="1")
    env.pop("PYTHONPATH", None)
    env.pop("PYTHONHOME", None)

    def invoke(section, args, expected=0):
        cmd = [package / manifest[section]["program"][0], *args]
        started = time.monotonic()
        result = subprocess.run(cmd, cwd=package, env=env, capture_output=True, timeout=180)
        raw = result.stdout + result.stderr
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError:
            # Setup progress is UTF-8. PowerShell's diagnostic table may use
            # the Windows console code page for a non-ASCII installation path.
            if "--check-only" not in args or os.name != "nt":
                raise
            text = raw.decode("oem")
        if result.returncode != expected:
            raise RuntimeError(f"Exit {result.returncode} for {section}: {text[-400:]}")
        # Media paths can contain private folder names.
        labels = [a.split("=", 1)[0] if a.startswith(("--disc1=", "--disc2=", "--update="))
                  else a for a in args]
        print(section, *labels, f"{time.monotonic()-started:.1f}s", flush=True)
        return text

    def protected():
        files = {}
        for folder in manifest["saves"]:
            path = Path(folder.replace("{data}", str(data)))
            if not path.resolve().is_relative_to(data):
                raise ValueError("Non-local profile path")
            for file in path.rglob("*"):
                if file.is_file():
                    files[file.relative_to(data)] = hashlib.sha256(file.read_bytes()).digest()
        return files

    def build_snapshot():
        files = {}
        for path in (data / "build").iterdir():
            if path.is_file():
                with path.open("rb") as stream:
                    files[path.name] = (path.stat().st_mtime_ns, hashlib.file_digest(stream, "sha256").digest())
        return files

    def prepare_args(picks):
        args = []
        for arg in manifest["prepare"]["args"]:
            key = re.search(r"\{input:([^}]+)\}", arg)
            if not key:
                args.append(arg)
            elif key[1] in picks:
                args.append(arg.replace(key[0], str(picks[key[1]])))
        return args

    before = protected()
    original = build_snapshot()
    assert "Ready to play" in invoke("prepare", ["--verify"])
    assert manifest["prepare"]["keeps_copy"]
    picks = {} if media is None else dict(zip(("disc1", "disc2", "update"),
                                              (p.resolve(strict=True) for p in media), strict=True))
    # A retained installation can lose the entire original set or only some
    # inputs. Use the actual SDK argument templates for every remaining subset.
    for count in range(len(picks) + 1):
        for available in itertools.combinations(picks, count):
            args = prepare_args({name: picks[name] for name in available})
            assert args == ["--prepare", *(f"--{name}={picks[name]}" for name in available)]
            text = invoke("prepare", args)
            assert "Using the existing build" in text
            progress = [float(p) for p in re.findall(r"(?m)^progress ([0-9.]+) ", text)]
            assert progress == sorted(progress) and 0 <= progress[0] and progress[-1] == 1
            assert all(Path(path.replace("{data}", str(data))).is_file()
                       for path in manifest["prepare"]["done"])
    for key in picks:
        args = prepare_args({**picks, key: package / "README.md"})
        text = invoke("prepare", args, 1)
        assert re.search(rf"(?m)^wrong-input {key} .+", text)
        assert "Ready to play" not in text and (data / "ready").is_file()
    assert build_snapshot() == original
    assert "RecompLauncher manages updates" in invoke("prepare", ["--download-update"], 1)
    display = expected_display(data)
    for index in (1, 2):
        args = [*manifest["start"]["args"], "--check-only"]
        for setting in manifest["settings"]:
            args.extend(setting["choices"][index]["args"])
        text = invoke("start", args)
        assert version in text and re.search(r"\bDisplay\s*:\s*" + re.escape(display) + r"\b", text), text[-800:]
        for name in ("AudioThread", "ShowFps", "SkipIntro"):
            assert re.search(fr"\b{name}\s*:\s*{index==1}\b", text), text[-800:]
    assert before == protected()
    print("Isolated SDK command checks passed, protected files:", len(before))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("data", type=Path)
    parser.add_argument("--media", type=Path, nargs=3, metavar=("DISC1", "DISC2", "PATCH"),
                        help="Also test all subsets of the original media and each rejected input")
    args = parser.parse_args()
    test(args.package, args.data, args.media)
