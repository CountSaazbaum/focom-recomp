"""Offline release inputs. Only members of verified upstream archives may be bundled."""
import hashlib
from pathlib import Path, PurePosixPath
import zipfile

ROOT = Path(__file__).resolve().parents[2]
CACHE = ROOT / "local/release-tools"
SOURCES = {
    "python": ("https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip",
               "4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3"),
    "pwsh": ("https://github.com/PowerShell/PowerShell/releases/download/v7.7.1/PowerShell-7.7.1-win-x64.zip",
             "8f4c3878c8da9a5a599c23294fd585ab3c4269a4ec140cf18b7904cdca132a48"),
    "llvm": ("https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/"
             "llvm-mingw-20261215-ucrt-x86_64.zip",
             "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797"),
    # Built locally from the pinned FFmpeg sources by build_media.py.
    "media": ("ffmpeg-f8dfad3613-win64-smush.zip",
              "a50a19df4ba08023eb7e455d3d2c046a8946c16cc8f3c7cd39c08ceca9327b51"),
}


# Only the startup objects and libraries requested by the pinned C driver
# and native_build.py. No profiling runtime, C++ SDK or unrelated import libs.
LINK_INPUTS = {
    "crt2.o", "crtbegin.o", "crtend.o", "libmingw32.a", "libmoldname.a",
    "libmingwex.a", "libmsvcrt.a", "libadvapi32.a", "libshell32.a",
    "libuser32.a", "libkernel32.a", "libgdi32.a", "libwinmm.a", "libopengl32.a",
}


def select(group, name):
    if group == "llvm":
        if name.startswith("x86_64-w64-mingw32/lib/"):
            return name.removeprefix("x86_64-w64-mingw32/lib/") in LINK_INPUTS
        return (name in {"LICENSE.TXT", "bin/clang.exe", "bin/clang-23.exe", "bin/ld.lld.exe",
                         "bin/libLLVM-23.dll", "bin/libclang-cpp.dll", "bin/libc++.dll",
                         "bin/libunwind.dll", "bin/libwinpthread-1.dll", "bin/libffi-8.dll",
                         "lib/clang/23/lib/windows/libclang_rt.builtins-x86_64.a"}
                or name.startswith("lib/clang/23/include/")
                or name.startswith("include/") and not name.startswith("include/c++/"))
    if group == "media":
        return name in {"LICENSE.txt", "bin/ffmpeg.exe", "bin/ffprobe.exe"} or (
            name.startswith("bin/") and name.endswith(".dll"))
    return True


def payloads():
    seen = set()
    for group, (url, expected) in SOURCES.items():
        path = CACHE / url.rsplit("/", 1)[-1]
        with path.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                raise ValueError(f"Unverified toolchain input: {path.name}")
            with zipfile.ZipFile(stream) as archive:
                for item in archive.infolist():
                    if item.is_dir():
                        continue
                    name = item.filename
                    if group in ("llvm", "media"):
                        name = name.split("/", 1)[1]
                    if not select(group, name):
                        continue
                    if group == "media":
                        name = name.removeprefix("bin/")
                    target = f"tools/{group}/{name}"
                    if (".." in PurePosixPath(name).parts or ":" in name or "\\" in name
                            or name.startswith("/") or target.casefold() in seen):
                        raise ValueError(f"Invalid toolchain member: {name}")
                    seen.add(target.casefold())
                    data = archive.read(item)
                    if name == "python312._pth":
                        data = (b"python312.zip\n.\n../../local/python\n../../scripts/portable\n"
                                b"../../scripts/media\n../../scripts/windows\n")
                    yield target, data


if __name__ == "__main__":
    for key, data in payloads():
        path = CACHE / "test" / key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
