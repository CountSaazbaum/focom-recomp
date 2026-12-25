"""Build the verified local translation with the packaged LLVM-MinGW compiler."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import re
import struct
import subprocess
import time

from cpu_context import adapt
from fast_lift import workers
from native_cache import Units

ROOT = Path(__file__).resolve().parents[2]
FLAGS = ["-fms-extensions", "-std=c11", "-ffp-contract=off", "-fno-strict-aliasing",
         "-fwrapv", "-DRECOMP_RETADDR=0u", "-DRECOMP_MEM_BASE=0", "-DRECOMP_TRACE=1",
         "-Wno-unused-value", "-DNDEBUG", "-O2"]


def split(source, out, limit=3 * 1024**2):
    if source.stat().st_size <= limit or source.name == "recomp_dispatch.c":
        yield source
        return
    data = source.read_bytes()
    starts = [m.start() for m in re.finditer(rb"(?m)^void sub_[A-F0-9]{8}\(void\) \{", data)]
    if not starts:
        raise ValueError(f"No functions in {source.name}")
    prefix = data[:starts[0]]
    start = starts[0]
    for end in starts[1:] + [len(data)]:
        if end - start >= limit or end == len(data):
            part = out / f"{source.stem}_{start}.c"
            part.write_bytes(prefix + data[start:end])
            yield part
            start = end


def game_icons(image, dest):
    """Create a Win32 .res from the player's verified game, without loading its code."""
    import pefile

    def resource(kind, name, language, data):
        header = struct.pack("<IIHHHHIHHII", len(data), 32, 0xffff, kind, 0xffff, name,
                             0, 0x1030, language, 0, 0)
        return header + data + bytes(-len(data) % 4)

    icons = {}
    with pefile.PE(str(image), fast_load=True) as exe:
        exe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]])
        for kind in exe.DIRECTORY_ENTRY_RESOURCE.entries:
            if kind.id not in (3, 14):
                continue
            for name in kind.directory.entries:
                for lang in name.directory.entries:
                    entry = lang.data.struct
                    icons[kind.id, name.id, lang.id] = exe.get_data(entry.OffsetToData, entry.Size)
    if {(kind, name) for kind, name, _ in icons} != {(3, 23), (3, 24), (14, 128)}:
        raise ValueError("Unexpected game icon resources")
    dest.write_bytes(resource(0, 0, 0, b"") + b"".join(resource(*key, data) for key, data in icons.items()))


def compile_all(work, progress, compiler=None, output=None, *, cache=None, older=(), force=False,
                stats=None, recipe=None, previous=None, quick=False):
    trial = work / "local/update11-lift"
    out = output or trial / "build"
    out.mkdir(exist_ok=True)
    cc = compiler or ROOT / "tools/llvm/bin/clang.exe"
    src = work / "src"
    runtime = trial / "src/runtime"
    kit = work / "local/tools/runtime/recomp32"
    gen = trial / "src/recomp/gen"
    gl = src / "render/gl40"
    includes = [out, src / "guest_runtime", gen, runtime, kit, src / "platform", gl]
    types = out / "recomp_types.h"
    # COFF selectany coalesces shared header definitions across split units.
    header = adapt((kit / types.name).read_text(encoding="utf-8"))
    types.write_text(header.replace("__attribute__((weak))", "__declspec(selectany)"), encoding="utf-8")
    # MinGW's __forceinline includes extern, incompatible with static.
    stack = (src / "guest_runtime/cpu_stack.h").read_text(encoding="utf-8")
    (out / "cpu_stack.h").write_text(stack.replace("static __forceinline",
                                     "static inline __attribute__((always_inline))"), encoding="utf-8")
    flags = [*FLAGS, *["-I" + str(p) for p in includes]]
    hosts = [*sorted(runtime.glob("*.c")), src / "guest_runtime/hot_context.c",
             *sorted(gl.glob("*.c")), kit / "image_loader.c", kit / "recomp_trace.c"]
    guests = []
    for path in sorted(gen.glob("recomp_*.c")):
        modified = gen.parent / "update" / path.name
        guests.extend(split(modified if modified.exists() else path, out))
    if not (guests or quick) or not cc.is_file():
        raise ValueError("Missing translation or portable compiler")
    files = hosts + guests
    count = workers(305)
    units = Units(work, cc, includes, FLAGS)
    if cache and not force:
        units.use(cache, older, previous)
    if quick:
        guest_objects = units.restore_guests(out, recipe)
    else:
        guest_objects = [p.stem + ".obj" for p in guests]
        units.plan(recipe, guest_objects)
    objects = [p.stem + ".obj" for p in hosts] + guest_objects
    # Keep compiler inputs inside the portable tree even on development PCs.
    env = {k: v for k, v in os.environ.items()
           if k.upper() not in ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "INCLUDE")}

    def compile_one(source):
        obj = out / (source.stem + ".obj")
        extra = []
        if source.name in ("imports_gen.c", "recomp_trace.c"):
            extra.extend(["-include", types])
        if source in guests:
            extra.append("-DFOCOM_INDEXED_ICALL=1")
        if units.restore(source, obj, extra):
            return 0
        depfile = obj.with_suffix(".d")
        start = time.monotonic()
        with obj.with_suffix(".log").open("wb") as log:
            subprocess.run([cc, *flags, *extra, "-MD", "-MF", depfile, "-MT", "unit",
                            "-c", source, "-o", obj], cwd=out, env=env,
                           stdout=log, stderr=subprocess.STDOUT, check=True)
        try:
            units.record(source, obj, extra, units.dependencies(source, depfile))
        except (OSError, ValueError, KeyError):
            # An unsupported dependency path must never become a cache hit.
            pass
        return time.monotonic() - start

    with (work / "compile.log").open("w", encoding="utf-8") as log, ThreadPoolExecutor(count) as pool:
        print(f"{count} workers", file=log, flush=True)
        jobs = {pool.submit(compile_one, p): p for p in sorted(files, key=lambda x: -x.stat().st_size)}
        try:
            for n, task in enumerate(as_completed(jobs), 1):
                seconds = task.result()
                state = "reused" if not seconds else "compiled"
                print(f"{jobs[task].name} {seconds:.2f} {state}", file=log, flush=True)
                progress(.60 + .35 * n / len(files), f"Compiling {n}/{len(files)}")
        finally:
            for job in jobs:
                job.cancel()
        reused = len(units.reused)
        if stats is not None:
            stats.update(objects_reused=reused, objects_compiled=len(objects) - reused)
        progress(.95, f"Linking the game ({reused}/{len(objects)} objects reused)")
        game_icons(trial / "game/Focom.exe", out / "game.res")
        (out / "objects.rsp").write_text("\n".join(objects), encoding="ascii")
        subprocess.run([cc, "-fuse-ld=lld", "--rtlib=compiler-rt", "--unwindlib=none",
                        "-o", "focom.exe", "@objects.rsp", "game.res", "-Wl,--image-base,0x140000000",
                        "-Wl,--stack,16777216", "-Wl,-Map,focom.map", "-static", "-lgdi32",
                        "-luser32", "-lwinmm", "-lopengl32", "-ladvapi32"], cwd=out,
                       stdout=log, stderr=subprocess.STDOUT, check=True)
    if cache:
        try:
            units.save(cache, out)
        except OSError:
            progress(.97, "Object cache unavailable. The game was built successfully.")
    return out
