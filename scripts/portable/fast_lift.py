"""Portable profile for the verified 1.1 image. All game code is generated locally."""
from concurrent.futures import ProcessPoolExecutor
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
PROFILE = json.loads((HERE / "profile11.json").read_text(encoding="ascii"))


def workers(mib=190):
    logical = os.cpu_count() or 2
    limit = min(10, max(1, logical - 2))
    if sys.platform == "win32":
        import ctypes
        status = (ctypes.c_ulonglong * 8)()
        status[0] = ctypes.sizeof(status)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
            available = min(status[2], status[4]) // 1024**2
            limit = min(limit, max(1, (available - 480) // mib))
    return limit


def check(path, expected):
    digest = hashlib.sha256(path.read_bytes().replace(b"\r\n", b"\n")).hexdigest()
    if digest != expected:
        raise ValueError(f"Unexpected 1.1 translation in {path.name}")


def catalog(image, path):
    if hashlib.sha256(image).hexdigest() != PROFILE["image"]:
        raise ValueError("No matching local build profile")
    bounds = HERE / "bounds11.csv"
    check(bounds, PROFILE["bounds"])
    items = []
    for line in bounds.read_text(encoding="ascii").splitlines():
        start, end, alias = line.split(",")
        items.append(dict(address=int(start, 16), end=int(end, 16),
                          entry_kind="alias" if int(alias) else "start"))
    path.write_text(json.dumps({"functions": items}), encoding="ascii")


def import_rows(iat):
    # The input PE supplies all symbols and addresses. Only calling conventions
    # and stack sizes from the reference SDK are needed on the player's PC.
    rows = []
    for address, (dll, name) in sorted(iat.items()):
        rows.append((address, dll, name, name, *PROFILE["abi"][dll + "!" + name]))
    return rows


class BranchDecoder:
    """Avoid disassembling the entire remaining function at every branch."""
    @staticmethod
    @lru_cache(maxsize=1024)
    def block(address, upper):
        return tuple(md.disasm(memoryview(code)[address-base:upper-base], address, count=12))

    def disasm(self, view, address):
        upper = address + len(view)
        while address < upper:
            block = self.block(address, upper)
            yield from block
            if len(block) < 12:
                break
            address = block[-1].address + block[-1].size


def _initialize(entries):
    global driver, md, lifter, code, base, stop, starts
    sys.path.insert(0, os.getcwd())
    import run_lift as driver
    info = driver.analyze_pe(driver.EXE)
    base, stop = info.code_start, info.code_end
    text = next(s for s in info.sections if s.name == ".text")
    code = Path(driver.EXE).read_bytes()[text.raw_offset:][:min(text.virtual_size, text.raw_size)]
    md = driver.Cs(driver.CS_ARCH_X86, driver.CS_MODE_32)
    md.detail = True
    starts = {a for a, end, alias in entries if not alias}
    lifter = driver.Lifter(iat_map=driver.build_iat_map(info), lifted={a for a, _, _ in entries})


def _translate(subset):
    chunk = []
    for address, bound, _ in subset:
        name = f"sub_{address:08X}"
        end, _ = driver.true_extent(BranchDecoder(), code, base, stop, address, min(stop, bound), starts)
        if address in driver.HOST_SHIM:
            body = f"/* {name}: host-shimmed */\nextern void {name}(void);\n"
        else:
            body = "void %s(void) { }\n" % name
            if end > address:
                instructions, leaders = driver.linear_disassemble_function(md, code, base, address, end)
                if instructions:
                    body = driver.lift_function_linear(lifter, name, instructions, leaders, address)
        chunk.append((body, address, name))
    return chunk


def restore_chunks(folder, candidates):
    """Only restore the exact C files approved for this translation profile."""
    restored = 0
    for name, expected in PROFILE["generated"].items():
        if not (name.startswith("recomp_") and name[7:11].isdigit() and name.endswith(".c")):
            continue
        dest = folder / name
        for root in candidates:
            source = root / name
            try:
                if not source.is_file() or source.resolve() != source:
                    continue
                data = source.read_bytes()
                if hashlib.sha256(data.replace(b"\r\n", b"\n")).hexdigest() != expected:
                    continue
            except OSError:
                continue
            dest.write_bytes(data)
            restored += 1
            break
    return restored


def translate(byaddr):
    # Embedded Python deliberately excludes the current directory from sys.path.
    run_lift = sys.modules["__main__"]
    entries = [(a, v["end"], v.get("entry_kind") == "alias") for a, v in sorted(byaddr.items())]
    if len(entries) != 39247:
        raise ValueError("Unexpected 1.1 entry count")
    jobs = list(enumerate(entries[i:i+400] for i in range(0, len(entries), 400)))
    # Keep only one file's worth of results in the parent and preserve order.
    count = workers()
    print(f"Translating with {count} workers", flush=True)
    done = 0
    with ProcessPoolExecutor(count, initializer=_initialize, initargs=(entries,)) as pool:
        for i, subset in jobs:
            path = Path(run_lift.OUT) / f"recomp_{i:04d}.c"
            if path.is_file():
                check(path, PROFILE["generated"][path.name])
                done += len(subset)
                print(f"{done}/{len(entries)} (cached)", flush=True)
                continue
            parts = [subset[k:k+16] for k in range(0, len(subset), 16)]
            chunk = [row for part in pool.map(_translate, parts) for row in part]
            run_lift.write_chunk(run_lift.OUT, i, chunk)
            check(path, PROFILE["generated"][path.name])
            done += len(chunk)
            del chunk
            print(f"{done}/{len(entries)}", flush=True)
    return [(a, f"sub_{a:08X}") for a, _, _ in entries], len(jobs)


def customize(name, source):
    if name == "gen_imports.py":
        start = source.index("    r = ArgcResolver()")
        end = source.index("    derived = hand", start)
        return source[:start] + "    from fast_lift import import_rows\n    rows = import_rows(iat)\n" + source[end:]
    start = source.index("    for addr in sorted(chosen_set):")
    end = source.index("    # Every function the catalog knows", start)
    return source[:start] + ("    from fast_lift import translate\n"
                             "    entries, idx = translate(byaddr)\n") + source[end:]


def verify(trial):
    for name in ("imports_gen.c", "recomp_funcs.h", "recomp_dispatch.c"):
        directory = "runtime" if name == "imports_gen.c" else "recomp/gen"
        check(trial / "src" / directory / name, PROFILE["generated"][name])
