"""Offline portable setup, shared by the standalone UI and RecompLauncher."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(Path(__file__).resolve().parent), str(ROOT / "scripts/media"),
                str(ROOT / "local/forcecommander/tools")]
from audit_update11 import update_files
from cd_image import DATA_SECTOR, RAW_SECTOR, Mode1View, cue_tracks, identify
from import_german import MANIFEST, install_resources, install_audio, staging_directory
from import_launcher import extract, save_assets
from iso_extract import walk
from make_focom_ini import render
from verify_install import (MEDIA, LOGICAL_VOLUMES, AUDIO_PATH, UPDATE_EXE, UPDATE_RPK,
                            UPDATE_RPK_SHA, regular_install_path, verify_install, verify_discs)


class WrongInput(ValueError):
    """RecompLauncher can reopen the exact file picker on a failed check."""
    def __init__(self, field, reason):
        super().__init__(f"wrong-input {field} {reason}")


def progress(fraction, message):
    print(f"progress {fraction:.3f} {message}", flush=True)


def atomic_write(path, contents):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temp:
        temp.write(contents)
    try:
        os.replace(temp.name, path)
    finally:
        Path(temp.name).unlink(missing_ok=True)


def configure(game, record):
    """Only derived startup paths change when the player moves a game."""
    # The original game reads its paths through the Windows ANSI APIs.
    encoding = "mbcs" if os.name == "nt" else "ascii"
    text = render(str(game)).replace("\n", "\r\n")
    ini = text.encode(encoding, errors="strict")
    if ini.decode(encoding) != text:
        raise ValueError("Choose a folder name supported by the Windows system code page.")
    entry = next(item for item in record["files"] if item["path"] == "Focom.ini")
    digest = hashlib.sha256(ini).hexdigest()
    if entry.get("sha256") != digest or not (game / "Focom.ini").is_file():
        entry.update(size=len(ini), sha256=digest)
        atomic_write(game / "Focom.ini", ini)
        atomic_write(game / MANIFEST, json.dumps(record, indent=2).encode("utf-8"))


def read_disc(path, number):
    cue = None
    if path.suffix.lower() == ".cue":
        if path.stat().st_size > 65536:
            raise ValueError("Oversized CUE")
        cue = identify(path)
        sources = cue_tracks(path, shared=True)
    elif path.suffix.lower() == ".iso":
        sources = [(path, {"track": 1, "mode": "MODE1/2048", "indexes": {1: 0}})]
    else:
        raise ValueError("Choose an ISO or CUE")
    if len(sources) > 1:
        return read_multitrack(cue, sources, number)

    (image, info), = sources
    if info["indexes"][1] or info["mode"] not in ("MODE1/2048", "MODE1/2352"):
        raise ValueError("Expected one MODE1 data track starting at sector zero")
    raw = info["mode"] == "MODE1/2352"
    size = image.stat().st_size
    count, trailing = divmod(size, RAW_SECTOR if raw else DATA_SECTOR)
    if trailing:
        raise ValueError("Incomplete data sector")
    with image.open("rb") as stream:
        view = Mode1View(stream, 0) if raw else stream
        view.seek(16 * DATA_SECTOR)
        pvd = view.read(DATA_SECTOR)
        sectors = int.from_bytes(pvd[80:84], "little")
        if pvd[:7] != b"\x01CD001\x01" or not sectors <= count <= sectors + 450:
            raise ValueError("Invalid ISO volume or padding")
        candidates = {digest: edition for edition, discs in LOGICAL_VOLUMES.items()
                      for length, digest in [discs[number]] if length == sectors}
        if not candidates:
            raise ValueError("Unknown disc length")
        view.seek(0)
        digest = hashlib.sha256()
        for start in range(0, sectors, 1024):
            digest.update(view.read(min(1024, sectors - start) * DATA_SECTOR))
        if digest.hexdigest() not in candidates or any(view.read((count - sectors) * DATA_SECTOR)):
            raise ValueError("Unexpected data track")
    record = {"disc": number, "volume_sha256": digest.hexdigest(), "tracks": [
        dict(file=image.name, size=size, track=1, mode="MODE1/2352" if raw else "ISO/2048",
             indexes={"1": 0}, program_sectors=count, volume=f"FOCOM_{number}")]}
    if cue:
        record["cue"] = cue
    return candidates[digest.hexdigest()], record


def read_multitrack(cue, sources, number):
    # The audited mixed-mode pressing has two more tracks. Require every
    # referenced BIN, including the audio and the mirrored data session.
    if number != 2 or len(sources) != 3:
        raise ValueError("Unsupported multitrack layout")
    record = {"disc": number, "cue": cue, "verified_tracks": True, "tracks": []}
    offsets = {}
    for (track_path, track), expected in zip(sources, MEDIA[number][1], strict=True):
        mode, digest, start, sectors = expected
        base = offsets.get(track_path, 0)
        offsets[track_path] = base + start + sectors
        indexes = {key: value - base for key, value in track["indexes"].items()}
        if track["mode"] != mode or indexes != ({0: 0, 1: start} if start else {1: 0}):
            raise ValueError("Unexpected mixed-mode track")
        length = (start + sectors) * RAW_SECTOR
        with track_path.open("rb") as stream:
            stream.seek(base * RAW_SECTOR)
            actual = hashlib.sha256()
            for offset in range(0, length, 1024**2):
                actual.update(stream.read(min(length - offset, 1024**2)))
        if actual.hexdigest() != digest:
            raise ValueError("Unexpected mixed-mode data")
        profile = dict(file=track_path.name, size=length, sha256=digest, source_start=base,
                       track=track["track"], mode=mode, program_sectors=sectors,
                       indexes={str(key): value for key, value in indexes.items()})
        if mode == "AUDIO":
            profile["install_path"] = AUDIO_PATH
        else:
            profile["volume"] = f"FOCOM_{number}"
        if track["track"] == 3:
            profile["extents_from_track"] = 1
        record["tracks"].append(profile)
    if any(path.stat().st_size != end * RAW_SECTOR for path, end in offsets.items()):
        raise ValueError("Unexpected mixed-mode file size")
    return "de", record


def disc_view(stream, track):
    if track["mode"] == "MODE1/2352":
        return Mode1View(stream, track.get("source_start", 0) + track["indexes"]["1"])
    return stream


def inventory(disc, directory):
    # The disc and every track already match the built-in fingerprints. The
    # installed resource inventory is independently checked by verify_install.
    audits = []
    for track in disc["tracks"]:
        audit = {}
        if track["mode"] != "AUDIO":
            with (directory / track["file"]).open("rb") as f:
                items = list(walk(disc_view(f, track), joliet=True))
                unique = len({name.casefold() for name, _, _ in items}) == len(items)
                audit = {"volume": track["volume"], "unique_casefolded_paths": unique,
                         "filesystems": {"joliet": [
                             {"path": name, "lba": sector, "size": size} for name, sector, size in items]}}
        audits.append(audit)
    return {"tracks": audits}


def import_media(data, disc1, disc2, update):
    edition = None
    progress(.02, "Checking update 1.1")
    try:
        if update.stat().st_size != 4500983:
            raise ValueError("Unexpected patch size.")
        patch = update_files(update)
    except (OSError, ValueError) as error:
        raise WrongInput("update", "Select the original FocomUpdate1_1.exe.") from error
    exe = patch["Common/Resource/Focom.exe"]
    rpk = patch["Common/" + UPDATE_RPK]
    if hashlib.sha256(exe).hexdigest() != UPDATE_EXE or hashlib.sha256(rpk).hexdigest() != UPDATE_RPK_SHA:
        raise ValueError("Unsupported patch contents")
    dirs = {1: disc1.parent, 2: disc2.parent}
    discs = []
    for number, path in enumerate([disc1, disc2], 1):
        progress(.06 * number, f"Checking CD {number}")
        try:
            detected, disc = read_disc(path, number)
            if edition and edition != detected:
                raise ValueError("Mixed language editions")
            edition = detected
            discs.append(disc)
        except (OSError, ValueError) as error:
            raise WrongInput(f"disc{number}", f"Check disc {number}, its edition and all related tracks.") from error
    verify_discs(discs, edition)
    game = data / "game"
    if game.exists():
        if installed(game)["edition"] != edition:
            raise ValueError("This folder contains a different edition. Choose a separate folder.")
        return
    audits = [inventory(disc, dirs[disc["disc"]]) for disc in discs]
    needed = sum(row["size"] for audit in audits for row in audit["tracks"][0]["filesystems"]["joliet"]
                 if row["path"].casefold().startswith("resource/"))
    if shutil.disk_usage(data).free < needed + len(exe) + len(rpk) + 32 * 1024**2:
        raise ValueError("Not enough free space for both CDs.")
    with staging_directory(data) as stage:
        progress(.18, "Importing game files")
        files, skipped = install_resources(None, stage, audits, discs, walk, disc_dirs=dirs)
        if len(discs[1]["tracks"]) > 1:
            files[AUDIO_PATH] = install_audio(dirs[2], stage, discs[1]["tracks"][1])
        progress(.26, "Applying update 1.1")
        for key in ("focom.exe", "resource/focom.exe"):
            (stage / files[key]["path"]).write_bytes(exe)
            files[key].update(sha256=UPDATE_EXE, size=len(exe))
        (stage / UPDATE_RPK).write_bytes(rpk)
        files[UPDATE_RPK] = dict(path=UPDATE_RPK, sha256=UPDATE_RPK_SHA, size=len(rpk))
        for folder in ("Options", "Resource/GameFiles", "Resource/Players"):
            (stage / folder).mkdir(exist_ok=True)
        track = discs[0]["tracks"][0]
        with (dirs[1] / track["file"]).open("rb") as f:
            save_assets(extract(disc_view(f, track), walk), stage / "launcher")
        record = dict(schema_version=1, edition=edition, engine_sha256=UPDATE_EXE, discs=discs,
                      files=[*files.values(), dict(path="Focom.ini")], unimported=skipped)
        configure(stage, record)
        progress(.31, "Verifying installed files")
        verify_install(stage, data / "cache/verified.json", update11=True)
        stage.rename(game)
        configure(game, record)


def installed(game):
    return json.loads(regular_install_path(game, MANIFEST).read_text(encoding="utf-8"))


@contextmanager
def lock(data):
    import msvcrt
    with (data / "setup.lock").open("a+b") as f:
        f.seek(0)
        try:
            msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise ValueError("Another setup is running.") from error
        yield


def setup(args):
    data = args.data.resolve()
    data.mkdir(parents=True, exist_ok=True)
    game = data / "game"
    if game.is_symlink() or game.is_junction():
        raise ValueError("Expected a local game directory.")
    with lock(data):
        if args.prepare:
            inputs = [args.disc1, args.disc2, args.update]
            if all(inputs):
                import_media(data, *inputs)
            elif not game.exists():
                raise ValueError("Select CD 1, CD 2 and FocomUpdate1_1.exe.")
        record = installed(game)
        configure(game, record)
        cache = data / "cache/verified.json" if not args.verify else None
        if cache:
            cache.parent.mkdir(parents=True, exist_ok=True)
        verify_install(game, cache, update11=True)
        if args.import_only:
            progress(1, "Media verified")
            return
        from build_game import build, current
        if args.prepare or args.rebuild:
            build(data, game / "Focom.exe", progress, args.rebuild)
        if not current(data / "build"):
            raise ValueError("A local game build is required. Run setup again.")
        if args.prepare or args.rebuild:
            atomic_write(data / "ready", b"1.1\n")
        if args.launch_check:
            print("FOCOM_2")
        else:
            progress(1, "Ready to play")


def launcher(args):
    from build_game import current
    data = args.data.resolve()
    game = data / "game"
    if game.is_symlink() or game.is_junction():
        raise ValueError("Expected a local game directory.")
    if game.exists():
        # A retained import can resume without discs. Never import over partial
        # game files or confuse a missing manifest with a fresh installation.
        try:
            record = installed(game)
            if (record["schema_version"] != 1 or record["edition"] not in ("de", "en")
                    or record["engine_sha256"] != UPDATE_EXE or not record["files"]
                    or not record["discs"]):
                raise ValueError("Invalid media manifest")
            entries = {item["path"]: item["size"] for item in record["files"]}
            if not {"Focom.exe", "Focom.ini", UPDATE_RPK} <= entries.keys():
                raise ValueError("Missing import record")
            # Focom.ini is regenerated at setup when the folder moves.
            for name, size in entries.items():
                if name != "Focom.ini" and regular_install_path(game, name).stat().st_size != size:
                    raise ValueError("Incomplete media file")
        except (KeyError, TypeError, ValueError, FileNotFoundError, NotADirectoryError) as error:
            raise ValueError("Incomplete game import.") from error
    elif any((data / name).exists() for name in ("ready", "build/build.json")):
        raise ValueError("Incomplete game import.")
    ready = game.exists() and (data / "ready").is_file() and current(data / "build")
    if not ready and args.play and not args.check_only:
        # A new runtime may need a new build even when the SDK sees prior
        # completion markers. Use the retained game, without asking for discs.
        args.prepare = True
        setup(args)
        ready = True
    ps = ROOT / "tools/pwsh/pwsh.exe"
    if not ps.is_file():
        raise ValueError("Missing portable PowerShell. Extract the complete ZIP.")
    if not (ROOT / "scripts/portable/launcher.ps1").is_file():
        raise ValueError("Missing launcher.ps1. Extract the complete ZIP.")
    command = [str(ps), "-NoProfile", "-NonInteractive", "-STA", "-File",
               str(ROOT / "scripts/portable/launcher.ps1"), "-Data", str(args.data.resolve()),
               "-LauncherMonitor", str(args.launcher_monitor)]
    if args.play:
        command.append("-Play")
    if not ready:
        command.append("-NeedsSetup")
    if args.check_only:
        command.append("-CheckOnly")
    for key in ("intro", "fps", "audio_thread"):
        value = getattr(args, key)
        if value:
            command.extend(["-" + key.replace("_", ""), value])
    env = dict(os.environ, FOCOM_PORTABLE_PYTHON=sys.executable, POWERSHELL_TELEMETRY_OPTOUT="1",
               POWERSHELL_UPDATECHECK="Off")
    if not os.getenv("RECOMPLAUNCHER_DATA") and os.getenv("RECOMPLAUNCHER") != "1" and (
            args.data.resolve() == ROOT / "recompdata") and not args.check_only:
        from update_install import session, UpdateError
        try:
            with session(ROOT):
                return subprocess.run(command, env=env, stderr=subprocess.PIPE)
        except UpdateError as error:
            raise ValueError("Another standalone launcher or update is running.") from error
    return subprocess.run(command, env=env, stderr=subprocess.PIPE)


def main(start):
    if sys.stdout is None:
        sys.stdout = open(os.devnull, "w")
    if sys.stderr is None:
        sys.stderr = open(os.devnull, "w")
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version",
                        version="FoCom Recomp " + (ROOT / "VERSION").read_text(encoding="ascii").strip())
    mode = parser.add_mutually_exclusive_group()
    for name in ("prepare", "rebuild", "verify", "launch-check", "play", "settings", "download-update"):
        mode.add_argument("--" + name, action="store_true")
    parser.add_argument("--data", type=Path, default=Path(os.environ.get("RECOMPLAUNCHER_DATA") or ROOT / "recompdata"))
    parser.add_argument("--launcher-monitor", type=int, default=0)
    parser.add_argument("--check-only", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--intro", choices=["skip", "show"])
    parser.add_argument("--fps", choices=["on", "off"])
    parser.add_argument("--audio-thread", choices=["on", "off"])
    for name in ("disc1", "disc2", "update"):
        parser.add_argument("--" + name, type=Path)
    parser.add_argument("--import-only", action="store_true", help=argparse.SUPPRESS)
    try:
        args = parser.parse_args()
        if args.download_update:
            from updates import download
            download(args.data, progress)
        elif args.prepare or args.verify or args.rebuild or args.launch_check:
            setup(args)
        else:
            sys.exit(start(args, launcher))
    except WrongInput as error:
        parser.exit(1, f"{error}\n")
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, StopIteration, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Setup failed: {error}\n")


if __name__ == "__main__":
    from startup import start
    main(start)
