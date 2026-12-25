#!/usr/bin/env python3
"""Import the audited Force Commander CDs into a local Windows installation."""

import argparse
import hashlib
import json
import shutil
import sys
import uuid
from contextlib import contextmanager, nullcontext
from pathlib import Path

from cd_image import DATA_SECTOR, RAW_SECTOR, Mode1View, cue_tracks, identify, portable_parts

LOCAL = Path(__file__).resolve().parents[2] / "local"
MANIFEST = "media-manifest.json"
EXE_SHA256 = "b8e6c27c00f5abe137de4d866304446851ee3d3cf88b6cff27b51894a1f0e573"


@contextmanager
def staging_directory(parent):
    """Keep the parent ACL when the staging directory becomes the installation."""
    stage = parent / f".focom-import-{uuid.uuid4().hex}"
    stage.mkdir()
    try:
        yield stage
    finally:
        if stage.exists():
            if stage.resolve() != stage:
                raise ValueError(f"Staging path changed during import: {stage}")
            shutil.rmtree(stage)


def source_signature(path):
    stat = path.stat()
    return stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns


def verify_input(path, expected, signatures):
    signatures[path] = source_signature(path)
    stat = identify(path)
    if any(stat[key] != expected[key] for key in ("file", "size", "sha256")):
        raise ValueError(f"{path.name} differs from the media audit")
    return stat


def verified_discs(source, audit, edition):
    selected = sorted((disc for disc in audit if disc["edition"] == edition), key=lambda disc: disc["disc"])
    if [disc["disc"] for disc in selected] != [1, 2]:
        raise ValueError(f"The audit must contain exactly CD 1 and CD 2 for {edition}")
    discs = []
    signatures = {}
    for disc in selected:
        if len(portable_parts(disc["file"])) != 1:
            raise ValueError("A disc image must be a basename in the source directory")
        image = source / disc["file"]
        if edition == "en":
            stat = verify_input(image, disc, signatures)
            sectors, trailing = divmod(stat["size"], DATA_SECTOR)
            layout = {"track": 1, "mode": "ISO/2048", "indexes": {"1": 0}, "program_sectors": sectors}
            (audited,) = disc["tracks"]
            if trailing or any(audited[key] != value for key, value in layout.items()):
                raise ValueError(f"Unexpected ISO track layout in {image.name}")
            discs.append({"disc": disc["disc"], "tracks": [{**stat, **layout}]})
            continue
        record = {"disc": disc["disc"], "cue": verify_input(image, disc, signatures), "tracks": []}
        tracks = cue_tracks(image)
        expected_modes = ["MODE1/2352"] if disc["disc"] == 1 else ["MODE1/2352", "AUDIO", "MODE1/2352"]
        if [track["mode"] for _, track in tracks] != expected_modes:
            raise ValueError(f"Unexpected track layout in {image.name}")
        for (path, track), audited in zip(tracks, disc["tracks"], strict=True):
            stat = verify_input(path, audited, signatures)
            indexes = {str(number): position for number, position in track["indexes"].items()}
            if any(audited[key] != value for key, value in {
                "track": track["track"], "mode": track["mode"], "indexes": indexes,
            }.items()):
                raise ValueError(f"{path.name} has different CUE indexes than the media audit")
            sectors, trailing = divmod(stat["size"], RAW_SECTOR)
            if trailing or track["indexes"][1] >= sectors:
                raise ValueError(f"Invalid track length for {path.name}")
            program_sectors = sectors - track["indexes"][1]
            if program_sectors != audited["program_sectors"]:
                raise ValueError(f"{path.name} has a different program length than the media audit")
            record["tracks"].append({
                **track, **stat, "indexes": indexes, "program_sectors": program_sectors,
            })
        discs.append(record)
    return selected, discs, signatures


def read_data_directory(view, track, audit, walk, expected_volume):
    view.seek(16 * DATA_SECTOR)
    descriptor = view.read(DATA_SECTOR)
    volume = descriptor[40:72].decode("ascii").strip()
    if descriptor[:7] != b"\x01CD001\x01" or audit["volume"] != volume or volume != expected_volume:
        raise ValueError(f"Expected ISO 9660 volume {expected_volume} in {track['file']}")
    try:
        files = sorted(walk(view, joliet=True))
    except SystemExit as error:
        raise ValueError(f"Unable to read the Joliet directory in {track['file']}") from error
    expected = sorted((item["path"], item["lba"], item["size"]) for item in audit["filesystems"]["joliet"])
    if files != expected:
        raise ValueError(f"The Joliet directory in {track['file']} differs from the audit")
    if not audit["unique_casefolded_paths"] or len({name.casefold() for name, _, _ in files}) != len(files):
        raise ValueError(f"Ambiguous Joliet filenames in {track['file']}")
    track["volume"] = volume
    return files


def write_payload(view, size, output=None):
    """Hash the payload and optionally write it to a new file."""
    digest = hashlib.sha256()
    with output.open("xb") if output is not None else nullcontext() as writer:
        while size:
            count = min(size, 1024 * 1024)
            chunk = view.read(count)
            if len(chunk) != count:
                raise ValueError("Unexpected end of media payload")
            digest.update(chunk)
            if writer is not None:
                writer.write(chunk)
            size -= count
    return digest.hexdigest()


def install_resources(source, stage, audited_discs, discs, walk, *, disc_dirs=None):
    files = {}
    directory_names = {}
    entrypoint = None
    skipped = []
    for audit, disc in zip(audited_discs, discs, strict=True):
        directory = disc_dirs[disc["disc"]] if disc_dirs else source
        track = disc["tracks"][0]
        with (directory / track["file"]).open("rb") as raw:
            view = Mode1View(raw, track["indexes"]["1"]) if track["mode"] == "MODE1/2352" else raw
            inventory = read_data_directory(view, track, audit["tracks"][0], walk, f"FOCOM_{disc['disc']}")
            if len(disc["tracks"]) > 1:
                mirror = disc["tracks"][2]
                with (directory / mirror["file"]).open("rb") as second_session:
                    mirror_view = Mode1View(second_session, mirror.get("source_start", 0) + mirror["indexes"]["1"])
                    if read_data_directory(mirror_view, mirror, audit["tracks"][2], walk, track["volume"]) != inventory:
                        raise ValueError("CD 2 track 3 contains an independent directory")
                mirror["extents_from_track"] = 1
            track_bytes = track["program_sectors"] * DATA_SECTOR
            excluded = []
            for name, sector, size in inventory:
                parts = portable_parts(name)
                if sector < 0 or size < 0 or sector * DATA_SECTOR + size > track_bytes:
                    raise ValueError(f"Invalid extent for {name} on CD {disc['disc']}")
                if parts[0].casefold() != "resource":
                    excluded.append(name)
                    continue
                relative = ["Resource"]
                for part in parts[1:-1]:
                    key = "/".join([*relative, part]).casefold()
                    directory_names.setdefault(key, {
                        "resource/forcecommand": "forcecommand",
                        "resource/movies": "Movies",
                        "resource/music": "Music",
                    }.get(key, part))
                    relative.append(directory_names[key])
                parts = [*relative, parts[-1]]
                key = "/".join(parts).casefold()
                if key in (
                    "resource/appname.ini", "resource/forcecommand/forcecommand.gpl",
                    "resource/forcecommand/forcecommand.rpk",
                ):
                    parts[-1] = parts[-1].lower()
                origin = {"disc": disc["disc"], "track": track["track"], "name": name, "lba": sector}
                prior = files.get(key)
                if prior is not None and prior["size"] != size:
                    raise ValueError(f"Different sizes for {name} on the two CDs")
                output = stage.joinpath(*parts) if prior is None else None
                if output is not None:
                    output.parent.mkdir(parents=True, exist_ok=True)
                view.seek(sector * DATA_SECTOR)
                digest = write_payload(view, size, output)
                if prior is not None:
                    if prior["sha256"] != digest:
                        raise ValueError(f"Conflicting content for {name} on the two CDs")
                    prior["sources"].append(origin)
                    continue
                installed = {"path": "/".join(parts), "size": size, "sha256": digest, "sources": [origin]}
                files[key] = installed
                if disc["disc"] == 1 and key == "resource/focom.exe":
                    entrypoint = installed
            skipped.append({"disc": disc["disc"], "paths_outside_resource": excluded})

    if entrypoint is None or entrypoint["sha256"] != EXE_SHA256:
        raise ValueError("CD 1 does not contain the supported Focom.exe")
    shutil.copyfile(stage / entrypoint["path"], stage / "Focom.exe")
    files["focom.exe"] = {**entrypoint, "path": "Focom.exe"}
    return files, skipped


def install_audio(source, stage, track):
    relative = "media/cd2/track02.cdda"
    output = stage / relative
    output.parent.mkdir(parents=True, exist_ok=True)
    with (source / track["file"]).open("rb") as raw:
        raw.seek(track.get("source_start", 0) * RAW_SECTOR)
        digest = write_payload(raw, track["size"], output)
    if digest != track["sha256"]:
        raise ValueError(f"{track['file']} changed during import")
    track["install_path"] = relative
    return {"path": relative, "size": track["size"], "sha256": digest}


def validate_existing(dest, manifest):
    existing = dest / MANIFEST
    if not existing.is_file() or json.loads(existing.read_text(encoding="utf-8")) != manifest:
        raise ValueError(f"{dest} already holds a different installation")
    for entry in manifest["files"]:
        path = dest / entry["path"]
        if not path.resolve().is_relative_to(dest):
            raise ValueError(f"Installed file refers outside the installation: {path}")
        stat = identify(path)
        if stat["size"] != entry["size"] or stat["sha256"] != entry["sha256"]:
            raise ValueError(f"Installed file differs from the recorded payload: {path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--edition", choices=("de", "en"), default="de")
    parser.add_argument("--audit", type=Path, default=LOCAL / "reports" / "media-audit.json")
    parser.add_argument("--upstream", type=Path, default=LOCAL / "forcecommander")
    args = parser.parse_args()
    sys.path.insert(0, str(args.upstream / "tools"))
    try:
        from iso_extract import walk
        from make_focom_ini import check, render

        dest = args.destination.resolve()
        if dest == LOCAL.resolve() or not dest.is_relative_to(LOCAL.resolve()):
            raise ValueError(f"Choose an installation directory under {LOCAL}")
        if dest.exists() and not (dest / MANIFEST).is_file():
            raise ValueError(f"{dest} exists without a media manifest")
        startup_data = render(str(dest)).replace("\n", "\r\n").encode("ascii")
        audited_discs, discs, signatures = verified_discs(
            args.source, json.loads(args.audit.read_text(encoding="utf-8")), args.edition,
        )
        sizes = {
            item["path"].casefold(): item["size"]
            for disc in audited_discs for item in disc["tracks"][0]["filesystems"]["joliet"]
            if item["path"].casefold().startswith("resource/")
        }
        audio = discs[1]["tracks"][1] if args.edition == "de" else None
        needed = sum(sizes.values()) + sizes["resource/focom.exe"] + len(startup_data)
        if audio:
            needed += audio["size"]
        dest.parent.mkdir(parents=True, exist_ok=True)
        if shutil.disk_usage(dest.parent).free < needed:
            raise ValueError(f"Approximately {needed} bytes are needed for a staged import")
        with staging_directory(dest.parent) as stage:
            files, skipped = install_resources(args.source, stage, audited_discs, discs, walk)
            if audio:
                audio_entry = install_audio(args.source, stage, audio)
                files[audio_entry["path"]] = audio_entry
            for folder in ("Resource/GameFiles", "Resource/Players", "Options"):
                (stage / folder).mkdir(exist_ok=True)
            if missing := check(str(stage)):
                raise ValueError(f"Installation is missing {missing}")
            for path, signature in signatures.items():
                if source_signature(path) != signature:
                    raise ValueError(f"{path.name} changed during import")
            (stage / "Focom.ini").write_bytes(startup_data)
            files["focom.ini"] = {
                "path": "Focom.ini", "size": len(startup_data),
                "sha256": hashlib.sha256(startup_data).hexdigest(),
            }
            manifest = {
                "schema_version": 1, "edition": args.edition, "engine_sha256": EXE_SHA256,
                "discs": discs, "files": [files[key] for key in sorted(files)],
                "unimported": skipped,
            }
            (stage / MANIFEST).write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n")
            if dest.exists():
                validate_existing(dest, manifest)
                print(f"Verified the existing installation at {dest}")
            else:
                stage.rename(dest)
                print(f"Imported {len(files)} files into {dest}")
    except (OSError, ValueError, KeyError, TypeError, ImportError) as error:
        parser.exit(1, f"Import failed: {error}\n")


if __name__ == "__main__":
    main()
