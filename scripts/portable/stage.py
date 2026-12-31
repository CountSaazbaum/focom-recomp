"""Assemble a local Windows developer preview. No network or publishing step."""
import base64
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

from runtime_inputs import portable_crt
from versioning import read_version
from updates import PROJECT
from toolchain import payloads
from functools import lru_cache

ROOT = Path(__file__).resolve().parents[2]
VERSION = read_version()
ARTIFACT = f"FoCom-Recomp-{VERSION}-preview-Windows-x64.zip"
PROGRAM = "FoCom-Recomp.exe"
DEBUGGER = "tools/playtest-debug.exe"
INVENTORY = "scripts/portable/contents.json"
CAPSTONE = "local/python/capstone/lib/capstone.dll"
CAPSTONE_SHA = "651096794b3c3c2a1df24345e22844a0311fca56a4f74ea1cfa29107983760e1"

# List individual inputs. A checkout can also contain discs, machine-specific
# notes, generated C, binaries, debugging output and private player profiles.
FILES = {
    "": "LICENSE README.md VERSION recomplauncher.json THIRD_PARTY.md",
    "scripts/portable/licenses/": """libffi.txt llvm-compiler-license.txt mingw-authors.txt mingw-copying.txt
                    mingw-disclaimer.txt mingw-profile-exception.txt mingw-profile.txt
                    mingw-public-domain.txt mingw-runtime.txt mingw-w64.txt winpthreads.txt
                    winstorecompat.txt""",
    "scripts/portable/": """prepare.py startup.py startup.csv build_game.py runtime_inputs.py launcher.ps1 setup.ps1 setup.csv
                            fast_lift.py profile11.json bounds11.csv native_build.py native_cache.py
                            previous_units.json updates.py versioning.py update_remote.py update_install.py
                            update_ui.ps1 update_ui.csv""",
    "scripts/media/": """audit_update11.py cd_image.py import_german.py import_launcher.py
                         stream_movie.py verify_install.py""",
    "scripts/windows/": """launcher.ps1 launcher-languages.csv launcher-tips.csv start.ps1 display.ps1 version.ps1
        DisplayModes.cs playtest-debug.cpp build_update11.py build-msvc.cmd compile-debugger.cmd
        profile.json update11-addresses.json update11-bodies.json update11-passes.json guest.cmake
        rebuild.py hot_lift.py cpu_context.py wide_lift.py submit_lift.py optimize_chunk.py""",
    "src/guest_runtime/": """command_points.h cpu_calls.h cpu_entry.h cpu_stack.h draw_bounds.h
        hangar.h hot_context.c iat.h indirect.h indirect_host.h native_geometry.h profile32.h
        skirmish_save.h splash_title.h submit_device.h submit_material.h unit_grid.h unit_grid_vm.h
        wide_display.h wide_input.h""",
    "src/platform/": """archive_view.h audio_profile.h frame_profile.h load_profile.h
        miles_buffers.h miles_worker.h mouse_queue.h movie_audio.h movie_framing.h movie_windows.c
        portable_settings.h texture_watch.h vertex_jobs.h""",
    "src/render/": """renderer.h gl40/guest_draw.c gl40/guest_draw.h gl40/guest_geometry.c
        gl40/guest_geometry.h gl40/texture_upload.c gl40/texture_upload.h
        gl40/wgl_context.c gl40/wgl_context.h""",
    "local/forcecommander/": """LICENSE CMakeLists.txt gen_imports.py run_lift.py
        tools/iso_extract.py tools/make_focom_ini.py""",
    "local/forcecommander/src/runtime/": """crt_shims.c ddraw_shims.c host_output.h imports.h
        raster.c raster.h recomp_runtime.c shims_impl.c stl_shims.c""",
    "local/tools/": """LICENSE NOTICE LICENSES/blast-zlib.txt LICENSES/ymfm-BSD-3-Clause.txt
        tools/pe/pe_analyze.py tools/pe/stdcall_argc.py tools/cpp/vtable_scan.py
        tools/disasm/disasm32.py tools/lift/generate.py tools/lift/lift32.py tools/lift/lift32_sse.py""",
    "local/tools/runtime/recomp32/": """image_loader.c image_loader.h recomp_trace.c
        recomp_trace.h recomp_types.h""",
    "local/pcrecomp/": "LICENSE NOTICE tools/lift/optimize32.py",
}


def wheel_inputs():
    for package in ("capstone-5.0.6", "pefile-2024.8.26"):
        base = ROOT / "local/python"
        info = package + ".dist-info"
        with (base / info / "RECORD").open(encoding="utf-8", newline="") as f:
            for name, signature, _ in csv.reader(f):
                if not re.fullmatch(r"(?:(?:capstone|ordlookup)/[\w]+|pefile|peutils)\.py", name) and \
                        name not in (info + "/LICENSE", info + "/LICENSE.TXT", "capstone/lib/capstone.dll"):
                    continue
                digest = hashlib.sha256((base / name).read_bytes()).digest()
                if signature != "sha256=" + base64.urlsafe_b64encode(digest).decode().rstrip("="):
                    raise ValueError(f"Local dependency differs from its manifest: {name}")
                yield "local/python/" + name


def inputs():
    return {folder + name for folder, names in FILES.items() for name in names.split()} | set(wheel_inputs())


@lru_cache(maxsize=1)
def tool_hashes():
    return {name: hashlib.sha256(data).digest() for name, data in payloads()}


def allowed():
    return inputs() | set(tool_hashes()) | {PROGRAM, DEBUGGER, INVENTORY}


def check_payload(name, data):
    if name == CAPSTONE:
        if hashlib.sha256(data).hexdigest() != CAPSTONE_SHA:
            raise ValueError("Unexpected Capstone library")
    elif name in (PROGRAM, DEBUGGER):
        if data[:2] != b"MZ" or len(data) > 1024 * 1024:
            raise ValueError("Unexpected bootstrap program")
    elif name.startswith("tools/"):
        if hashlib.sha256(data).digest() != tool_hashes()[name]:
            raise ValueError(f"Toolchain mismatch: {name}")
        if not name.startswith("tools/media/"):
            return
    else:
        text = data.decode("utf-8-sig")
        # This single hand-written host shim implements the MSVC stack probe.
        if name == "local/forcecommander/src/runtime/shims_impl.c":
            text = text.replace("void sub_" + "0056EB30(void) {", "", 1)
        if "\0" in text or re.search(r"(?i)\b[a-z]:[\\/]+(?:users|recomp)[\\/]|"
                                     r"\bvoid sub_[0-9a-f]{8}\(void\)\s*\{", text):
            raise ValueError(f"Host path, binary or generated code in {name}")
    # Search for the current machine's own identifiers without recording them.
    # Only the public project URL and attribution are intentional.
    if name in ("scripts/portable/updates.py", "README.md", "BUILD.md", "THIRD_PARTY.md"):
        data = data.replace(PROJECT.encode("ascii"), b"")
    if name == "LICENSE":
        data = data.replace(b"Copyright (c) 2026 Count Saazbaum", b"", 1)
    for value in (str(ROOT), os.getenv("USERPROFILE"), os.getenv("COMPUTERNAME"),
                  os.getenv("USERNAME"), *PRIVATE_IDS):
        if value and len(value) >= 5 and any(value.encode(enc).lower() in data.lower()
                                             for enc in ("utf-8", "utf-16-le")):
            raise ValueError(f"Local identifier in {name}")


PRIVATE_IDS = []


def verify_archive(path):
    with zipfile.ZipFile(path) as archive:
        names = archive.namelist()
        if len(set(names)) != len(names) or set(names) != allowed():
            raise ValueError("Package contents do not match the preview allowlist")
        if archive.read("VERSION").decode("ascii").strip() != VERSION:
            raise ValueError("Package version mismatch")
        if json.loads(archive.read(INVENTORY)) != sorted(set(names) - {INVENTORY}):
            raise ValueError("Package inventory mismatch")
        for name in names:
            check_payload(name, archive.read(name))


def verify_sources():
    for key in ("user.name", "user.email"):
        setting = subprocess.run(["git", "config", "--get", key], cwd=ROOT, capture_output=True, text=True)
        if not setting.returncode:
            PRIVATE_IDS.append(setting.stdout.strip())
    lock = ROOT / "upstream.json"
    if lock.is_file():
        expected = json.loads(lock.read_text(encoding="utf-8"))
        actual = upstream_hashes()
        if expected != actual:
            raise ValueError("Upstream sources differ from the clean export")
        return
    profile = json.loads((ROOT / "scripts/windows/profile.json").read_text())
    for directory, key in (("forcecommander", "forcecommander"), ("tools", "pcrecomp")):
        revision = subprocess.check_output(["git", "-C", str(ROOT / "local" / directory),
                                            "rev-parse", "HEAD"], text=True).strip()
        if revision != profile[key]:
            raise ValueError(f"Unexpected {directory} revision")
    import sys
    sys.path.insert(0, str(ROOT / "scripts/windows"))
    from setup_pcrecomp import verify
    verify(ROOT / "local/pcrecomp")


def upstream_hashes():
    return {folder + name: hashlib.sha256((ROOT / folder / name).read_bytes().replace(
            b"\r\n", b"\n")).hexdigest()
            for folder, names in FILES.items() if folder.startswith("local/") for name in names.split()}


def stage():
    verify_sources()
    folder = ROOT / "local/packages"
    folder.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder) as temp:
        work = Path(temp)
        number = VERSION.removeprefix("v")
        template = (ROOT / "scripts/portable/entry.rc.in").read_text(encoding="ascii")
        (work / "entry.rc").write_text(template.replace("@NUMBER@", number).replace(
            "@FIELDS@", number.replace(".", ",")), encoding="ascii")
        subprocess.run([str(ROOT / "scripts/windows/compile-debugger.cmd"), "portable-entry"],
                       cwd=work, check=True)
        subprocess.run([str(ROOT / "scripts/windows/compile-debugger.cmd"), "build"],
                       cwd=work, check=True)
        with zipfile.ZipFile(work / ARTIFACT, "w") as archive:
            for name in sorted(inputs() | {PROGRAM, DEBUGGER}):
                path = work / Path(name).name if name in (PROGRAM, DEBUGGER) else ROOT / name
                if path.resolve() != path or not path.is_file():
                    raise ValueError(f"Missing file or redirected input: {name}")
                payload = path.read_bytes()
                if name.endswith("/crt_shims.c"):
                    payload = portable_crt(payload.decode("utf-8")).encode("utf-8")
                check_payload(name, payload)
                archive.writestr(zipfile.ZipInfo(name), payload, compress_type=zipfile.ZIP_DEFLATED)
            for name, payload in payloads():
                archive.writestr(zipfile.ZipInfo(name), payload, compress_type=zipfile.ZIP_DEFLATED,
                                 compresslevel=2)
            archive.writestr(zipfile.ZipInfo(INVENTORY), json.dumps(sorted(archive.namelist())),
                             compress_type=zipfile.ZIP_DEFLATED)
        verify_archive(work / ARTIFACT)
        digest = hashlib.sha256((work / ARTIFACT).read_bytes()).hexdigest()
        # A ZIP moved from a private temporary directory would keep its ACL.
        with tempfile.NamedTemporaryFile(dir=folder, delete=False) as pending:
            with (work / ARTIFACT).open("rb") as source:
                shutil.copyfileobj(source, pending)
        try:
            Path(pending.name).replace(folder / ARTIFACT)
        finally:
            Path(pending.name).unlink(missing_ok=True)
        (folder / (ARTIFACT + ".sha256")).write_text(f"{digest}  {ARTIFACT}\n", encoding="ascii")
        (folder / "latest.json").write_text(json.dumps(dict(version=VERSION, sha256=digest,
            bytes=(folder / ARTIFACT).stat().st_size), indent=2) + "\n", encoding="ascii")
    print("Local developer preview verified:", ARTIFACT)


if __name__ == "__main__":
    stage()
