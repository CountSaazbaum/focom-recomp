#!/usr/bin/env python3
"""Verify an imported Force Commander installation from local files."""

import argparse
import hashlib
import json
import os
import re
import stat
import tempfile
from pathlib import Path

from cd_image import DATA_SECTOR, RAW_SECTOR, identify, portable_parts
from import_german import MANIFEST

PROFILE = Path(__file__).resolve().parents[1] / "windows" / "profile.json"
UPDATE_EXE = "8aa806d0c5f1783f0f9d60586ce3ae7a3a85cfa79908b98bc4ae0eed4d2031d2"
UPDATE_RPK = "Resource/forcecommand/fcv1p1.rpk"
UPDATE_RPK_SHA = "a83a06848cc002d6c0cd98a9c50b6cb98f7c67d379fcd9db93270bc3acf0eea0"
AUDIO_PATH = "media/cd2/track02.cdda"
STARTUP_PATHS = {
    "CheckCD": ".",
    "LoadAppFileName": "Resource/appname.ini",
    "RPKDir": "Resource/forcecommand",
    "Workspace": "Resource/forcecommand/forcecommand.gpl",
    "Movies": "Resource/Movies",
    "Music": "Resource/Music",
    "GameFiles": "Resource/GameFiles",
    "Players": "Resource/Players",
    "Options": "Options/FoCom.opt",
}

# Fingerprints from the audited German CUE sets. Each track record gives its
# mode, complete BIN hash, INDEX 01 and program-sector count.
MEDIA = {
    1: (
        "6226842ab141b8f1b567f13ada799530d3b8c54def9850aecffc5e16ed1877bc",
        [("MODE1/2352", "66b622cc4c070fe18da41430de4ebddc1436536f857f5be4eda26cc2a8e85ff1", 0, 266474)],
    ),
    2: (
        "93a11329ada920815ee9e50e275c88d045e70791d4a12987b9a028bfaaaa8982",
        [
            ("MODE1/2352", "3d19ca5636e55842d2c643f5f403aba931d4f60ad9638c9057d1fd58f88e7e9d", 0, 340431),
            ("AUDIO", "b01660fd01a97ca3eb0617850fd1ceca7bbeb3d07e7b5e5cc16cc75d8ebbc5e1", 150, 733),
            ("MODE1/2352", "704294cfe858cff58a0c6a6b83df963997b842cc51b1a745992dd87012b26bd8", 225, 1174),
        ],
    ),
}
ENGLISH_ISOS = {
    1: ("e9af68f66936e155906541cdc82fc4e2acc12a687e0c37a741a106051f0648c0", 258877),
    2: ("a4749c8535b3228a857155177ca9713df6bbc48bcd4747e9c282d979e86ccb3e", 307889),
}

# SHA-256 of the volume's logical 2048-byte sectors, excluding zero padding.
# This identifies the edition without relying on filename, wrapper or CUE bytes.
LOGICAL_VOLUMES = {
    "de": {
        1: (266174, "18a68b3fc32d1a7d7ceae41a19d3f1e63d50bd56c8129e466fcae17f6cece39f"),
        2: (339981, "5f1b391cbc1ec79098ed2ce92bca674b3020087e2498a77bb904186d21cd0901"),
    },
    "en": {
        1: (258725, "bdd14c49b07a10cd3e5da86aa8a324f827f46eda01aefce2c30d35b9eb68d5e7"),
        2: (307737, "2ac3d4e2a3e76f6debefc5976e77a9f80c014d7d3b56f3b1698337cf5110d370"),
    },
}

# Each digest covers the sorted (case-folded Joliet path, LBA, size, SHA-256)
# records, encoded as compact ASCII JSON. This pins the complete Resource
# inventory, including tracks shared by both discs, independently of the manifest.
RESOURCES = {
    "de": {
        1: (58, "83a4c499e235d5ad7ab37db288431bbb90c617bb6d081408408615b2d6ca3420"),
        2: (49, "4aa1925a597d433a41463eba06d0b8e3f7ee43cdb6586a3d7cca8470d55cc10a"),
    },
    "en": {
        1: (57, "5d540bc706535e37d47689559f6532f23bae0afc6d4fdea9bc05828fd2cf540b"),
        2: (49, "ad06e9b3d3a5e019f227bdf984115e5163543cb52920ec00b7544dd02af7d003"),
    },
}


def verify_discs(discs, edition):
    if not isinstance(discs, list) or [disc["disc"] for disc in discs] != [1, 2]:
        raise ValueError("Expected provenance for CD 1 and CD 2")
    for disc in discs:
        number = disc["disc"]
        if "volume_sha256" in disc:
            (track,) = disc["tracks"]
            sectors, digest = LOGICAL_VOLUMES[edition][number]
            stride = {"ISO/2048": DATA_SECTOR, "MODE1/2352": RAW_SECTOR}.get(track["mode"])
            if (not stride or disc["volume_sha256"] != digest or track["track"] != 1
                    or track["volume"] != f"FOCOM_{number}" or track["indexes"] != {"1": 0}
                    or not sectors <= track["program_sectors"] <= sectors + 450
                    or track["size"] != track["program_sectors"] * stride):
                raise ValueError(f"Incorrect logical CD {number} provenance")
            continue
        if edition == "en":
            (track,) = disc["tracks"]
            digest, sectors = ENGLISH_ISOS[number]
            values = {
                "track": 1, "mode": "ISO/2048", "sha256": digest, "indexes": {"1": 0},
                "size": sectors * DATA_SECTOR, "program_sectors": sectors, "volume": f"FOCOM_{number}",
            }
            if any(track[key] != value for key, value in values.items()):
                raise ValueError(f"Unexpected provenance for English CD {number}")
            continue
        cue_sha256, expected_tracks = MEDIA[number]
        # A renamed CUE is metadata only. For a fresh import the parser
        # enforces the layout and the full hashes of all three tracks below.
        if disc.get("verified_tracks") is True and number == 2:
            if not re.fullmatch(r"[a-f0-9]{64}", disc["cue"]["sha256"]):
                raise ValueError("Invalid CUE fingerprint")
        elif disc["cue"]["sha256"] != cue_sha256:
            raise ValueError(f"Unknown German CD {number} CUE fingerprint")
        for index, (track, expected) in enumerate(zip(disc["tracks"], expected_tracks, strict=True), 1):
            mode, digest, start, sectors = expected
            indexes = {"0": 0, "1": start} if start else {"1": 0}
            values = {
                "track": index, "mode": mode, "sha256": digest, "indexes": indexes,
                "size": (start + sectors) * RAW_SECTOR, "program_sectors": sectors,
            }
            if mode == "MODE1/2352":
                values["volume"] = f"FOCOM_{number}"
            if mode == "AUDIO":
                values["install_path"] = AUDIO_PATH
            if index == 3:
                values["extents_from_track"] = 1
            if any(track[key] != value for key, value in values.items()):
                raise ValueError(f"Unexpected provenance for German CD {number}, track {index}")


def regular_install_path(root, relative):
    parts = portable_parts(relative)
    path = root
    for index, part in enumerate(parts):
        path /= part
        meta = path.lstat()
        if stat.S_ISLNK(meta.st_mode) or (
            getattr(meta, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
        ):
            raise ValueError(f"Reparse point in installation path: {relative}")
        is_valid = stat.S_ISREG(meta.st_mode) if index == len(parts) - 1 else stat.S_ISDIR(meta.st_mode)
        if not is_valid:
            raise ValueError(f"Invalid installation path: {relative}")
    if not path.resolve(strict=True).is_relative_to(root):
        raise ValueError(f"Installation path lies outside the root: {relative}")
    return path


def verify_startup_paths(root, ini):
    remaining = set(STARTUP_PATHS)
    for line in ini.read_text(encoding="mbcs" if os.name == "nt" else "ascii").splitlines():
        parts = line.split(maxsplit=1)
        if not parts or parts[0] not in STARTUP_PATHS:
            continue
        directive = parts[0]
        if directive not in remaining:
            raise ValueError(f"Duplicate startup directive in Focom.ini: {directive}")
        if len(parts) != 2 or Path(parts[1]) != root / STARTUP_PATHS[directive]:
            raise ValueError(f"Focom.ini {directive} must point to this installation: {root}")
        remaining.remove(directive)
    if remaining:
        raise ValueError(f"Missing startup paths in Focom.ini: {', '.join(sorted(remaining))}")


def media_identity(source):
    """Include NTFS change time so restoring the write timestamp isn't a hit."""
    if os.name != "nt":
        return None
    import ctypes
    import msvcrt

    class BasicInfo(ctypes.Structure):
        _fields_ = [(name, ctypes.c_longlong) for name in
                    ("created", "access", "written", "changed")] + [("attributes", ctypes.c_ulong)]

    info = BasicInfo()
    handle = ctypes.c_void_p(msvcrt.get_osfhandle(source.fileno()))
    if not ctypes.windll.kernel32.GetFileInformationByHandleEx(
            handle, 0, ctypes.byref(info), ctypes.sizeof(info)):
        return None
    meta = os.fstat(source.fileno())
    if not meta.st_ino or not info.changed:
        return None
    return [meta.st_dev, meta.st_ino, meta.st_size, info.created, info.written, info.changed]


def verify_media(payload, entry, previous, verified):
    expected = entry["sha256"]
    with payload.open("rb") as source:
        identity = media_identity(source)
        if identity and previous.get(expected) == identity:
            verified[expected] = identity
            return True
        if hashlib.file_digest(source, "sha256").hexdigest() != expected:
            return False
        if identity:
            if identity != media_identity(source):
                raise ValueError(f"Media changed during verification: {entry['path']}")
            verified[expected] = identity
        return True


def save_cache(path, verified):
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile("w", dir=path.parent, delete=False) as out:
            json.dump(verified, out)
        try:
            os.replace(out.name, path)
        finally:
            Path(out.name).unlink(missing_ok=True)
    except OSError:
        pass  # The cache is optional even on a read-only installation.


def verify_install(root, media_cache=None, *, update11=False):
    root = root.resolve(strict=True)
    manifest_path = regular_install_path(root, MANIFEST)
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if type(manifest["schema_version"]) is not int or manifest["schema_version"] != 1:
        raise ValueError("Expected manifest schema 1")
    edition = manifest["edition"]
    if edition not in RESOURCES:
        raise ValueError(f"Unsupported media edition: {edition}")
    expected_resources = RESOURCES[edition]
    retail_sha = json.loads(PROFILE.read_text(encoding="utf-8"))["exe_sha256"]
    exe_sha256 = UPDATE_EXE if update11 else retail_sha
    if not update11 and (root / UPDATE_RPK).exists():
        raise ValueError("Update archive in retail installation")
    if manifest["engine_sha256"] != exe_sha256:
        raise ValueError("Installation does not match the pinned executable profile")
    verify_discs(manifest["discs"], edition)

    installed = {}
    source_rows = {number: [] for number in expected_resources}
    for entry in manifest["files"]:
        relative = entry["path"]
        if not isinstance(relative, str):
            raise ValueError("Installed file path must be a string")
        key = relative.casefold()
        if key in installed:
            raise ValueError(f"Duplicate installation path: {relative}")
        if type(entry["size"]) is not int or entry["size"] < 0 or not re.fullmatch(r"[a-f0-9]{64}", entry["sha256"]):
            raise ValueError(f"Invalid payload size or SHA-256 for {relative}")
        if key == UPDATE_RPK.casefold():
            if not update11 or entry["sha256"] != UPDATE_RPK_SHA or entry["size"] != 11436847:
                raise ValueError("Unexpected update archive")
        elif key.startswith("resource/"):
            origins = entry["sources"]
            discs = {origin["disc"] for origin in origins}
            if not origins or len(discs) != len(origins) or not discs.issubset(expected_resources):
                raise ValueError(f"Missing or ambiguous source provenance for {relative}")
            for origin in origins:
                if origin["track"] != 1 or origin["name"].casefold() != key:
                    raise ValueError(f"Incorrect source name or track for {relative}")
                # The disc inventory is immutable. Check the replacement
                # executable separately against the supported update.
                source_sha = entry["sha256"]
                if update11 and key == "resource/focom.exe":
                    if source_sha != UPDATE_EXE:
                        raise ValueError("Wrong resource executable for 1.1")
                    source_sha = retail_sha
                source_rows[origin["disc"]].append((key, origin["lba"], entry["size"], source_sha))
        installed[key] = entry

    for disc, (count, digest) in expected_resources.items():
        rows = source_rows[disc]
        data = json.dumps(sorted(rows), separators=(",", ":"), ensure_ascii=True).encode("ascii")
        if len(rows) != count or hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"CD {disc} Resource inventory for {edition} differs from the audited disc")
    if update11 and UPDATE_RPK.casefold() not in installed:
        raise ValueError("Missing update archive")
    if installed["focom.exe"]["sha256"] != exe_sha256:
        raise ValueError("Root Focom.exe does not match the pinned executable profile")
    if edition == "de" and len(manifest["discs"][1]["tracks"]) > 1:
        audio = manifest["discs"][1]["tracks"][1]
        if any(installed[AUDIO_PATH][key] != audio[key] for key in ("size", "sha256")):
            raise ValueError("Installed CD 2 audio does not match the audited track")
    elif AUDIO_PATH in installed:
        raise ValueError("Unverified audio track in data-only installation")
    if "focom.ini" not in installed:
        raise ValueError("Missing Focom.ini in the installation manifest")
    verify_startup_paths(root, regular_install_path(root, installed["focom.ini"]["path"]))

    previous, verified = {}, {}
    if media_cache:
        try:
            cached = json.loads(media_cache.read_text(encoding="utf-8"))
            if isinstance(cached, dict):
                previous = cached
        except (OSError, ValueError):
            pass
    for entry in installed.values():
        payload = regular_install_path(root, entry["path"])
        cacheable = (media_cache and entry["path"].casefold().startswith("resource/")
                     and payload.suffix.lower() in {".rpk", ".znm", ".imu"})
        if payload.stat().st_size != entry["size"] or not (
            verify_media(payload, entry, previous, verified) if cacheable
            else identify(payload)["sha256"] == entry["sha256"]
        ):
            raise ValueError(f"Installed payload differs from its manifest: {entry['path']}")
    if media_cache and verified != previous:
        save_cache(media_cache, verified)
    return manifest["discs"][1]["tracks"][0]["volume"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("install_root", type=Path)
    parser.add_argument("--playtest-cache", action="store_true")
    parser.add_argument("--update11", action="store_true")
    args = parser.parse_args()
    try:
        cache_name = "media-verified-en.json" if args.install_root.name.lower() == "spieltest-en" else "media-verified.json"
        if args.update11:
            cache_name = "media-verified-11-" + ("en" if args.install_root.name.endswith("-en") else "de") + ".json"
        cache = PROFILE.parents[2] / "local/spieltest-host" / cache_name
        label = verify_install(args.install_root, cache if args.playtest_cache else None, update11=args.update11)
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        parser.exit(1, f"Installation verification failed: {error}\n")
    print(label)


if __name__ == "__main__":
    main()
