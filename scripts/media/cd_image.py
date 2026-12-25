"""Read MODE1 and AUDIO tracks from local CUE images."""

import hashlib
import re
from pathlib import PureWindowsPath

RAW_SECTOR = 2352
DATA_SECTOR = 2048
SYNC = b"\x00" + b"\xff" * 10 + b"\x00"


def portable_parts(name):
    parts = name.split("/")
    for part in parts:
        if (
            not part
            or part in (".", "..")
            or part.endswith((".", " "))
            or any(c in '\\:*?"<>|' or ord(c) < 32 for c in part)
            or PureWindowsPath(part).is_reserved()
        ):
            raise ValueError(f"Unusable media path: {name!r}")
    return parts


def track_path(cue, name):
    if len(portable_parts(name)) != 1:
        raise ValueError(f"Expected a track beside the CUE: {name!r}")
    return cue.with_name(name)


class Mode1View:
    """Expose the user-data bytes of a raw MODE1 track as a seekable stream."""

    def __init__(self, source, index):
        self.source = source
        self.index = index
        self.position = 0

    def seek(self, position):
        self.position = position

    def read(self, length):
        if length == 0:
            return b""
        first, offset = divmod(self.position, DATA_SECTOR)
        sectors = (offset + length + DATA_SECTOR - 1) // DATA_SECTOR
        self.source.seek((self.index + first) * RAW_SECTOR)
        raw = self.source.read(sectors * RAW_SECTOR)
        if len(raw) != sectors * RAW_SECTOR:
            raise ValueError(f"Short data track at sector {first}")
        chunks = []
        for start in range(0, len(raw), RAW_SECTOR):
            if raw[start:start + 12] != SYNC or raw[start + 15] != 1:
                raise ValueError(f"Invalid MODE1 sector {first + start // RAW_SECTOR}")
            chunks.append(raw[start + 16:start + 16 + DATA_SECTOR])
        self.position += length
        return b"".join(chunks)[offset:offset + length]


def identify(path):
    with path.open("rb") as source:
        digest = hashlib.file_digest(source, "sha256").hexdigest()
    return {"file": path.name, "size": path.stat().st_size, "sha256": digest}


def cue_tracks(cue, *, shared=False):
    tracks = []
    filenames = set()
    pending = None
    for line in cue.read_text(encoding="utf-8-sig").splitlines():
        line = line.strip()
        if not line or line.upper().startswith("REM "):
            continue
        if match := re.fullmatch(r'FILE\s+(?:"([^"]+)"|([^\s"]+))\s+BINARY', line, re.I):
            name = match[1] or match[2]
            if pending is not None or name.casefold() in filenames:
                raise ValueError(f"Ambiguous FILE entry in {cue.name}")
            filenames.add(name.casefold())
            pending = track_path(cue, name)
        elif match := re.fullmatch(r"TRACK\s+(\d+)\s+(MODE1/2352|MODE1/2048|AUDIO)", line.upper()):
            number, mode = match.groups()
            if pending is None and shared and tracks:
                pending = tracks[-1][0]
            if pending is None or int(number) != len(tracks) + 1:
                raise ValueError(f"Invalid track order in {cue.name}: {line}")
            tracks.append((pending, {"track": int(number), "mode": mode, "indexes": {}}))
            pending = None
        elif match := re.fullmatch(r"INDEX\s+(\d+)\s+(\d+):(\d+):(\d+)", line.upper()):
            index, minutes, seconds, frames = map(int, match.groups())
            if pending is not None or not tracks:
                raise ValueError(f"INDEX without TRACK in {cue.name}")
            indexes = tracks[-1][1]["indexes"]
            if (
                seconds >= 60 or frames >= 75 or index not in (0, 1)
                or index <= max(indexes, default=-1)
            ):
                raise ValueError(f"Invalid track index in {cue.name}: {line}")
            indexes[index] = (minutes * 60 + seconds) * 75 + frames
        else:
            raise ValueError(f"Unsupported CUE record in {cue.name}: {line}")
    if pending is not None or not tracks or any(
        1 not in track["indexes"] or track["indexes"].get(0, 0) > track["indexes"][1]
        for _, track in tracks
    ):
        raise ValueError(f"Incomplete track indexes in {cue.name}")
    return tracks
