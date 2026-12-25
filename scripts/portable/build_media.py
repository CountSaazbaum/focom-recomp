"""Rebuild the replaceable movie tools and collect reviewed source archives, offline."""
import argparse
import ctypes
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import zipfile

from toolchain import CACHE, ROOT, SOURCES
from versioning import read_version


INPUTS = {
    "FFmpeg.tar.gz": (
        "https://api.github.com/repos/FFmpeg/FFmpeg/tarball/f8dfad36134d31b03ddeeae99437f158578bb4bd",
        "db3d31725d7e2aefe957333e76d1d138671573471e48826e2515ac4fbaf1d213"),
    "mingw-w64.tar.gz": (
        "https://codeload.github.com/mingw-w64/mingw-w64/tar.gz/6bbf64ca2c67b4571e8bd46024f6cdfe2f9c4875",
        "923b77197fc91a1e16eac5130d64fb205af626bc55e469b0038cfca4b7662e04"),
    "llvm-mingw.tar.gz": (
        "https://codeload.github.com/mstorsjo/llvm-mingw/tar.gz/75e3a85a31b8375785d5a8b1656b3c5bf1c5144a",
        "4e9cb6791a8f047f50b355b71400adaf9743a4eb548a4ec5db4a0fab897bbc3c"),
}
MAKE = ("https://repo.msys2.org/msys/x86_64/make-4.4.1-3-x86_64.pkg.tar.zst",
        "af0bdba17f06fe037f0194069adaa31a8fe45f1a11381501896aea1fae37bd5d")
PROGRAMS = ("ffmpeg.exe", "ffprobe.exe", "avcodec-62.dll", "avfilter-11.dll", "avformat-62.dll",
            "avutil-60.dll", "swresample-6.dll", "swscale-9.dll")


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verified(spec, name=None):
    url, digest = spec
    path = CACHE / (name or url.rsplit("/", 1)[-1])
    if sha(path) != digest:
        raise ValueError(f"Unverified build input {path.name}")
    return path


def build(work, git):
    if any(c.isspace() for c in str(work)):
        raise ValueError("Use a maintainer build directory without whitespace for GNU Make")
    with zipfile.ZipFile(verified(SOURCES["llvm"])) as llvm:
        llvm.extractall(work)
    compressed = verified(MAKE).read_bytes()
    lib = ctypes.CDLL(str(git / "mingw64/bin/libzstd.dll"))
    output = ctypes.create_string_buffer(8 * 1024**2)
    lib.ZSTD_decompress.restype = ctypes.c_size_t
    size = lib.ZSTD_decompress(output, len(output), compressed, len(compressed))
    if not 0 < size <= len(output):
        raise ValueError("Failed to decompress GNU Make")
    with tarfile.open(fileobj=io.BytesIO(output.raw[:size])) as archive:
        archive.extract("usr/bin/make.exe", path=work / "make-bin", filter="data")
    with tarfile.open(verified(INPUTS["FFmpeg.tar.gz"], "FFmpeg.tar.gz")) as archive:
        for member in archive:
            if member.isfile():
                member.name = member.name.split("/", 1)[1]
                archive.extract(member, path=work / "ffsrc", filter="data")
    # Keep version.sh from picking up the enclosing repository's revision.
    (work / "ffsrc/VERSION").write_bytes(b"n8.1.4-45-gf8dfad3613\n")
    recipe = Path(__file__).with_suffix(".sh").read_text(encoding="utf-8")
    (work / "build.sh").write_bytes(recipe.encode())
    subprocess.run([git / "bin/bash.exe", "--noprofile", "--norc", "build.sh"], cwd=work, check=True)
    pack(work / "ffb", work / "ffsrc")


def pack(output, source):
    name, expected = SOURCES["media"]
    with tempfile.TemporaryDirectory(dir=CACHE) as temp:
        path = Path(temp) / name
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr(zipfile.ZipInfo("ffmpeg/LICENSE.txt"), (source / "COPYING.LGPLv2.1").read_bytes())
            for file in PROGRAMS:
                binary = output / file if file.endswith(".exe") else output / ("lib" + file.split("-")[0]) / file
                data = binary.read_bytes()
                roots = (ROOT.as_posix(), str(ROOT), str(output.parent), output.parent.as_posix())
                if not data.startswith(b"MZ") or any(
                        p.lower().encode(enc) in data.lower() for p in roots for enc in ("utf-8", "utf-16-le")):
                    raise ValueError(f"Invalid movie tool or private path in {file}")
                archive.writestr(zipfile.ZipInfo("ffmpeg/bin/" + file), data)
        digest = sha(path)
        print(name, digest)
        if digest != expected:
            raise ValueError("Different media build. Review before changing the pinned digest.")
        shutil.copyfile(path, CACHE / name)


def sources():
    media = verified(SOURCES["media"])
    directory = ROOT / "local/packages/sources"
    directory.mkdir(exist_ok=True, parents=True)
    path = directory / f"FoCom-Recomp-{read_version()}-third-party-sources.zip"
    inputs = {name: verified(spec, name).read_bytes() for name, spec in INPUTS.items()}
    for name in ("LICENSE", "THIRD_PARTY.md", "BUILD.md", "scripts/portable/build_media.sh",
                 "scripts/portable/build_media.py", "scripts/portable/toolchain.py",
                 "scripts/portable/versioning.py", "VERSION"):
        inputs[name] = (ROOT / name).read_bytes()
    inputs["sources.json"] = (json.dumps(dict(archives=INPUTS, make=MAKE, llvm=SOURCES["llvm"],
        media=[media.name, sha(media)]), sort_keys=True, indent=2) + "\n").encode()
    inputs["changes.diff"] = b""  # No patches to FFmpeg.
    with zipfile.ZipFile(path, "w") as archive:
        for name, data in sorted(inputs.items()):
            archive.writestr(zipfile.ZipInfo(name), data)
    with zipfile.ZipFile(path) as archive:
        if set(archive.namelist()) != inputs.keys() or any(archive.read(k) != v for k, v in inputs.items()):
            raise ValueError("Source archive mismatch")
    path.with_suffix(".zip.sha256").write_text(f"{sha(path)}  {path.name}\n", encoding="ascii")
    print(path.name, sha(path))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sources-only", action="store_true")
    parser.add_argument("--git", type=Path, default=Path(os.environ["ProgramFiles"]) / "Git")
    args = parser.parse_args()
    if not args.sources_only:
        with tempfile.TemporaryDirectory(dir=CACHE) as folder:
            build(Path(folder), args.git.resolve())
    sources()
