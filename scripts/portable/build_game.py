"""Build the native 1.1 host locally. Use only packaged tools."""
from contextlib import redirect_stdout
import hashlib
import json
import re
from pathlib import Path
import shutil
import time
import sys
import tempfile
import uuid

ROOT = Path(__file__).resolve().parents[2]
WIN = ROOT / "scripts/windows"
LOCAL = ROOT / "local"
sys.path[:0] = [str(WIN), str(ROOT / "scripts/media"), str(LOCAL / "python")]
from audit_update11 import generate_lift
from verify_install import UPDATE_EXE
from import_german import staging_directory
from build_update11 import runtime, write_project
from runtime_inputs import portable_crt
from native_cache import CacheMiss, guest_recipe, old_builds

# Change when translation, host, toolchain or ABI changes, not for UI-only updates.
BUILD_VERSION = "win64-11-7"
PRODUCTS = ("focom.exe", "playtest-debug.exe")


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def current(folder):
    try:
        record = json.loads((folder / "build.json").read_text(encoding="utf-8"))
        return (record["version"] == BUILD_VERSION and record["source"] == UPDATE_EXE and
                all(sha(folder / name) == record["sha256"][name] for name in PRODUCTS))
    except PermissionError as error:
        raise ValueError("Windows denied access to the existing build. Check the folder permissions.") from error
    except (OSError, ValueError, KeyError, TypeError):
        return False


def copy_inputs(work):
    # Keep the relative layout expected by the compiler scripts without changing
    # the installed application, the old build or a developer's 1.1 tree.
    for folder in ("src", "local/tools/runtime/recomp32", "local/tools/tools/pe",
                   "local/tools/tools/disasm", "local/tools/tools/cpp", "local/tools/tools/lift"):
        for path in (ROOT / folder).rglob("*"):
            if path.suffix in (".c", ".h", ".py") and path.is_file():
                dest = work / path.relative_to(ROOT)
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, dest)
    scripts = work / "scripts/windows"
    scripts.mkdir(parents=True)
    for name in ("guest.cmake", "cpu_context.py", "optimize_chunk.py", "wide_lift.py", "submit_lift.py"):
        shutil.copyfile(WIN / name, scripts / name)


def previous_index(target):
    try:
        record = json.loads((target / "build.json").read_text(encoding="utf-8"))
        if record["source"] == UPDATE_EXE:
            return record.get("object_index")
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return None


def restore_interface(cache, trial, exe):
    import fast_lift
    try:
        for name in ("recomp/gen/recomp_funcs.h", "runtime/imports_gen.c"):
            dest = trial / "src" / name
            source = cache / "gen" / dest.name
            if source.resolve() != source:
                raise CacheMiss
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, dest)
            fast_lift.check(dest, fast_lift.PROFILE["generated"][dest.name])
    except (OSError, ValueError) as error:
        raise CacheMiss from error
    (trial / "game").mkdir()
    shutil.copyfile(exe, trial / "game/Focom.exe")


def compile_native(exe, work, progress, *, cache=None, force=False, previous=None, quick=False):
    if sha(exe) != UPDATE_EXE:
        raise ValueError("Expected the verified 1.1 game executable")
    import fast_lift
    from native_build import compile_all
    start = time.monotonic()
    if shutil.disk_usage(work).free < 3 * 1024**3:
        raise ValueError("Allow 3 GiB of free space for the local build.")
    copy_inputs(work)
    trial = work / "local/update11-lift"
    phases = {"catalog": (.32, "Analyzing the game"), "tables": (.43, "Checking tables"),
              "imports": (.44, "Checking imports"), "lift": (.45, "Translating functions")}

    def report(step, line):
        if step in ("catalog", "lift") and (match := re.search(r"\b(\d+)/(\d+)\b", line)):
            part, total = map(int, match.groups())
            if 0 < part <= total:
                start, label = phases[step]
                fraction = .12 if step == "lift" else .06
                progress(start + fraction * part / total, f"{label} {part}/{total}")

    older = old_builds(cache.parent) if cache and not force else []
    candidates = []
    if cache and not force:
        candidates = [cache / "gen", *(p / "src/recomp/gen" for p in older)]
        progress(.32, "Checking previous translations")
    recipe = guest_recipe(ROOT)
    if quick:
        restore_interface(cache, trial, exe)
        timing = {"translation_skipped": True}
    else:
        timing = generate_lift(exe.read_bytes(), trial, lambda step: progress(*phases[step]),
                               report, fast_lift, candidates)["seconds"]
        reused = timing.setdefault("chunks_reused", 0)
        progress(.575, f"Reused {reused}/99 translated source files")
    optimized = time.monotonic()
    progress(.58, "Checking dependencies" if quick else "Optimizing game functions")
    with (work / "optimization.log").open("w", encoding="utf-8") as log, redirect_stdout(log):
        if quick:
            runtime(trial)
        else:
            write_project(trial)
    crt = trial / "src/runtime/crt_shims.c"
    crt.write_text(portable_crt(crt.read_text(encoding="utf-8")), encoding="utf-8")
    compiling = time.monotonic()
    timing["optimize"] = round(compiling - optimized, 2)
    progress(.6, "Compiling the game")
    output = compile_all(work, progress, cache=cache, older=older, force=force, stats=timing,
                         recipe=recipe, previous=previous, quick=quick)
    shutil.copyfile(ROOT / "tools/playtest-debug.exe", output / "playtest-debug.exe")
    timing["compile"] = round(time.monotonic() - compiling, 2)
    if cache and not quick:
        try:
            (cache / "gen").mkdir(parents=True, exist_ok=True)
            gen = trial / "src/recomp/gen"
            for path in (*gen.glob("recomp_[0-9][0-9][0-9][0-9].c"),
                         gen / "recomp_funcs.h", trial / "src/runtime/imports_gen.c"):
                path.replace(cache / "gen" / path.name)
        except OSError:
            progress(.97, "Unable to retain all translated sources")
    timing["total"] = round(time.monotonic() - start, 2)
    (work / "timing.json").write_text(json.dumps(timing, indent=2), encoding="utf-8")
    return output


def build(data, exe, progress, force=False):
    target = data / "build"
    if not force and current(target):
        progress(.98, "Using the existing build")
        return
    cache = data / "cache"
    cache.mkdir(parents=True, exist_ok=True)
    work = cache / ("build-" + uuid.uuid4().hex[:12])
    work.mkdir()
    units = cache / "units-v1"
    if cache.resolve() != cache or units.resolve() != units or (units / "gen").resolve() != units / "gen":
        raise ValueError("Unexpected redirected cache path")
    # Keep one reusable set instead of leaving a gigabyte of generated code,
    # split sources and objects in every successful build's history.
    previous = None if force else previous_index(target)
    quick = bool(previous)
    while True:
        with tempfile.TemporaryDirectory(dir=cache, prefix="work-") as temp:
            scratch = Path(temp)
            try:
                output = compile_native(exe, scratch, progress, cache=units,
                                        force=force, previous=previous, quick=quick)
            except CacheMiss:
                if not quick:
                    raise
                quick = False
                progress(.32, "Rechecking individual translation units")
                continue
            finally:
                for log in (*scratch.glob("*.log"), *scratch.glob("local/update11-lift/*.log"),
                            *scratch.glob("local/update11-lift/build/*.log"),
                            scratch / "timing.json"):
                    if log.is_file() and log.stat().st_size:
                        log.replace(work / log.name)
            promote(target, output, work)
            return


def promote(target, output, work):
    # Moving an NTFS directory preserves its old ACL. Create the finished
    # product under the player's data folder, outside the private build cache.
    with staging_directory(target.parent) as staged:
        install_build(target, output, work, staged)


def install_build(target, output, work, staged):
    for name in (*PRODUCTS, "focom.map"):
        shutil.copyfile(output / name, staged / name)
    record = dict(version=BUILD_VERSION, source=UPDATE_EXE,
                  sha256={name: sha(staged / name) for name in PRODUCTS})
    if (output / "objects.json").is_file():
        record["object_index"] = sha(output / "objects.json")
    (staged / "build.json").write_text(json.dumps(record, indent=2), encoding="utf-8")
    if not current(staged):
        raise ValueError("The completed build failed verification.")
    if target.exists():
        target.rename(work / "previous")
    try:
        staged.rename(target)
    except OSError:
        if (work / "previous").exists():
            (work / "previous").rename(target)
        raise
