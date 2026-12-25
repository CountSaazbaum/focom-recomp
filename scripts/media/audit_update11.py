"""Compare the pinned LucasArts update to retail media without installing it."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import uuid
import time
import zlib


ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / "src/guest_runtime"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def update_files(path):
    # This exact package has a 1CNT wrapper and one MSZIP folder. Never load
    # its PE code or use cabinet names as filesystem paths.
    raw = path.read_bytes()
    if digest(raw) != "6c258a5e0347747937bd6576b56bffec236dc8041984a9126c6f6b18000e9400":
        raise ValueError("Unknown update package")
    seed, = struct.unpack_from("<I", raw, 114692)
    table = []
    for _ in range(256):
        seed = (214013 * seed + 2531011) & 0xffffffff
        table.append(((seed >> 16) & 255, (seed >> 24) & 127))
    cab = bytes(((value ^ table[i % 256][0]) - table[i % 256][1]) & 255
                for i, value in enumerate(raw[114696:-4]))
    if digest(cab) != "323ede0986d1025056c241bf1aa28fca50670d3ac181a6c4ef2951ca445f4ab5":
        raise ValueError("Unexpected cabinet")
    cursor, blocks, compression = struct.unpack_from("<IHH", cab, 36)
    contents = bytearray()
    for _ in range(blocks):
        packed, size = struct.unpack_from("<HH", cab, cursor + 4)
        cursor += 8
        if compression != 1 or cab[cursor:cursor + 2] != b"CK":
            raise ValueError("Expected MSZIP")
        decoder = zlib.decompressobj(-15, zdict=bytes(contents[-32768:]))
        chunk = decoder.decompress(cab[cursor + 2:cursor + packed])
        if len(chunk) != size or not decoder.eof:
            raise ValueError("Incomplete block")
        contents.extend(chunk)
        cursor += packed
    cursor = 44
    files = {}
    for _ in range(struct.unpack_from("<H", cab, 28)[0]):
        size, offset = struct.unpack_from("<II", cab, cursor)
        end = cab.index(0, cursor + 16)
        name = cab[cursor + 16:end].decode("ascii").replace("\\", "/")
        files[name] = bytes(contents[offset:offset + size])
        cursor = end + 1
    return files


def inventory(data):
    # Directory identifiers are sequential. The next identifier precedes
    # the corresponding name and parent. File entries carry both as well.
    offset, = struct.unpack_from("<I", data, 16)
    count, = struct.unpack_from("<I", data, offset + 24)
    pos = offset + 28
    names = {}
    for _ in range(count):
        key, size = struct.unpack_from("<II", data, pos)
        pos += 8
        names[key] = data[pos:pos + size].decode("latin1")
        pos += size
    folders, = struct.unpack_from("<I", data, pos + 24)
    pos += 40
    directories = {1: ""}
    for index in range(2, folders + 2):
        name, parent = struct.unpack_from("<II", data, pos)
        directories[index] = directories[parent] + "/" + names[name]
        pos += 28
    result = {}
    while pos < len(data) - 16:
        name, parent, start, size = struct.unpack_from("<II8xII", data, pos)
        path = directories[parent] + "/" + names[name]
        if path in result or start + size > offset + 20:
            raise ValueError(f"Unexpected RPK entry {path}")
        result[path] = (start, size, digest(data[start:start + size]))
        pos += 32
    expected = 20
    for start, size, _ in sorted(result.values()):
        if start != expected:
            raise ValueError("Non-contiguous RPK data")
        expected += size
    if pos != len(data) - 16 or expected != offset + 20:
        raise ValueError("Incomplete RPK directory")
    return result


def executable(data):
    import pefile

    image = pefile.PE(data=data, fast_load=True)
    image.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
    imports = {(dll.dll, item.name, item.ordinal): item.address
               for dll in image.DIRECTORY_ENTRY_IMPORT for item in dll.imports}
    text = next(section for section in image.sections if section.Name.rstrip(b"\0") == b".text")
    base = image.OPTIONAL_HEADER.ImageBase
    if base != 0x400000 or text.VirtualAddress != text.PointerToRawData:
        raise ValueError("Unexpected image layout")
    return {
        "sha256": digest(data),
        "entry": hex(base + image.OPTIONAL_HEADER.AddressOfEntryPoint),
        "text_bytes": text.Misc_VirtualSize,
        "imports": len(imports),
    }, imports


def signature(old, new, address):
    """Match at most 18 instructions, ignoring address and relative branch fields."""
    import capstone

    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    decoder.detail = True
    offset = address - 0x400000
    pattern = []
    fixed = 0
    for ins in decoder.disasm(old[offset:offset + 160], address, count=18):
        raw = bytes(ins.bytes)
        mask = set()
        for start, size in ((ins.disp_offset, ins.disp_size), (ins.imm_offset, ins.imm_size)):
            value = int.from_bytes(raw[start:start + size], "little")
            if size and ((size == 4 and 0x400000 <= value < 0x920000) or
                         ins.group(capstone.CS_GRP_BRANCH_RELATIVE)):
                mask.update(range(start, start + size))
        pattern.extend(b"." if i in mask else re.escape(bytes([byte])) for i, byte in enumerate(raw))
        fixed += len(raw) - len(mask)
        if ins.group(capstone.CS_GRP_RET) or ins.mnemonic in ("jmp", "int3"):
            break
    if fixed < 12:
        return None
    regex = re.compile(b"".join(pattern), re.DOTALL)

    def unique(data):
        match = regex.search(data, 0x1000, 0x3c3000)
        if match and not regex.search(data, match.start() + 1, 0x3c3000):
            return match.start() + 0x400000
        return None

    target = unique(new)
    return hex(target) if target and unique(old) == address else None


def compare_windows(old, new, profile, samples):
    """Compare equal-length instruction windows, never derive a patch from them."""
    import capstone

    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)

    def normalized(image, address, length):
        start = address - 0x400000
        decoded = decoder.disasm_lite(image[start:start + length], address)
        instructions = []
        size = 0
        for _, width, mnemonic, operands in decoded:
            operands = re.sub(r"0x[0-9a-f]{6,}", lambda m: "ADDR"
                              if 0x400000 <= int(m[0], 16) < 0x920000 else m[0], operands)
            instructions.append((mnemonic, operands))
            size += width
        return instructions, size

    # Manual hypotheses only. The first prologue has a duplicate and the
    # second candidate changes stack layout. Do not feed these to rebuild.py.
    manual = {0x554210: 0x554B80, 0x543C50: 0x5437F0}
    windows = {}
    for extent in profile["extents"]:
        addr = int(extent["entries"][0], 0)
        length = int(extent["end"], 0) - addr
        target = manual.get(addr) or int(samples[hex(addr)]["masked_candidate"], 0)
        left, left_size = normalized(old, addr, length)
        right, right_size = normalized(new, target, length)
        windows[hex(addr)] = {
            "candidate": hex(target), "manual": addr in manual, "bytes": length,
            "decoded": [left_size, right_size], "instructions": [len(left), len(right)],
            "same_shape": left == right and left_size == right_size == length,
        }
    return windows


def code_delta(old, new, profile):
    retail, a = executable(old)
    update, b = executable(new)
    if retail["sha256"] != profile["exe_sha256"]:
        raise ValueError("Expected the pinned retail executable")
    starts = [int(entry, 16) for item in profile["extents"] for entry in item["entries"]]
    samples = {}
    for address in [0x0056EB30, 0x00770F00, 0x00689900, *starts]:
        offset = address - 0x400000
        length = 48 if address == 0x0056EB30 else 16
        prefix = old[offset:offset + length]
        # A unique prefix is a search lead, not proof of function equivalence.
        samples[hex(address)] = {
            "same_prefix": new[offset:offset + length] == prefix,
            "masked_candidate": signature(old, new, address),
            "unique_candidate": hex(new.index(prefix) + 0x400000)
            if old.count(prefix) == new.count(prefix) == 1 else None,
        }
    return {"retail": retail, "update": update,
            "removed_imports": len(a.keys() - b.keys()), "new_imports": len(b.keys() - a.keys()),
            "moved_imports": sum(a[k] != b[k] for k in a.keys() & b.keys()),
            "samples": samples, "windows": compare_windows(old, new, profile, samples)}


def script_hooks(before, after):
    wide = (RUNTIME / "wide_input.h").read_text(encoding="utf-8")
    hangar = (RUNTIME / "hangar.h").read_text(encoding="utf-8")
    offsets = re.findall(r"FOCOM_(?:CAMERA|HANGAR)_OFFSET = (\d+)", wide + hangar)
    offsets += re.findall(r"^\s*\{(\d+), \d+, 0x[0-9a-f]+u,", wide, re.M)
    names = {item[0]: path for path, item in before.items()}
    if len(offsets) != 6:
        raise ValueError("Review the current script hook definitions")
    return [names[int(offset)] for offset in offsets if names[int(offset)] in after]


def saves(installation):
    # Hash files only. A matching name or leading word cannot validate a save.
    resource = installation / "Resource"
    return {path.relative_to(resource).as_posix(): digest(path.read_bytes())
            for folder in ("GameFiles", "Players")
            for path in sorted((resource / folder).glob("*")) if path.is_file()}


def trial_lift(image, code, profile):
    """Run the pinned front end in a fresh sibling of the tools checkout."""
    local = ROOT / "local"
    checkout = local / "forcecommander"
    for folder, key in [(checkout, "forcecommander"), (local / "tools", "pcrecomp")]:
        actual = subprocess.check_output(["git", "-C", str(folder), "rev-parse", "HEAD"], text=True)
        if actual.strip() != profile[key]:
            raise ValueError(f"Unexpected checkout revision for {folder}")
    candidate = code["samples"]["0x56eb30"]["unique_candidate"]
    if candidate != "0x56f5a0":
        raise ValueError("Unexpected stack probe")
    trial = local / "update11-lift"
    if trial.exists():
        trial = local / ("update11-" + uuid.uuid4().hex)
    print(f"Trial directory: {trial}", file=sys.stderr, flush=True)
    return generate_lift(image, trial)


def generate_lift(image, trial, notify=None, on_line=None, profile=None, cached=()):
    """Translate a local 1.1 image in an empty directory beside a copy of the tools."""
    local = ROOT / "local"
    checkout = local / "forcecommander"
    trial.mkdir()
    for name in ["analysis", "game", "src/runtime", "src/recomp/gen"]:
        (trial / name).mkdir(parents=True)
    (trial / "game/Focom.exe").write_bytes(image)
    for name in ["run_lift.py", "gen_imports.py"]:
        source = (checkout / name).read_text(encoding="utf-8")
        if name == "run_lift.py":
            if source.count("0x0056EB30") != 1:
                raise ValueError("Review HOST_SHIM in the lift driver")
            source = source.replace("0x0056EB30", "0x0056F5A0")
        if profile:
            source = profile.customize(name, source)
        (trial / name).write_text(source, encoding="utf-8")
    steps = {
        "catalog": ["../tools/tools/disasm/disasm32.py", "game/Focom.exe", "-o", "analysis/functions.json"],
        "tables": ["../tools/tools/cpp/vtable_scan.py", "game/Focom.exe", "-o", "analysis/vtables.json"],
        "imports": ["gen_imports.py"],
        "lift": ["run_lift.py", "--all"],
    }
    times = {}
    if profile and cached:
        start = time.monotonic()
        times["chunks_reused"] = profile.restore_chunks(trial / "src/recomp/gen", cached)
        times["restore"] = round(time.monotonic() - start, 2)
    paths = [local / "python"]
    if profile:
        paths.append(profile.HERE)
    for name, command in steps.items():
        if notify:
            notify(name)
        start = time.monotonic()
        if name == "catalog" and profile:
            profile.catalog(image, trial / "analysis/functions.json")
            times[name] = round(time.monotonic() - start, 2)
            continue
        with (trial / f"{name}.log").open("wb") as log:
            with subprocess.Popen([sys.executable, "-B", "-u", *command], cwd=trial,
                                  env=dict(os.environ, PYTHONPATH=os.pathsep.join(map(str, paths))),
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
                for line in process.stdout:
                    log.write(line)
                    log.flush()
                    if on_line:
                        on_line(name, line.decode("utf-8", errors="replace"))
                if process.wait():
                    raise subprocess.CalledProcessError(process.returncode, command)
        times[name] = round(time.monotonic() - start, 2)
    if profile:
        profile.verify(trial)
    report = json.loads((trial / "analysis/phase3_codegen.json").read_text(encoding="utf-8"))
    return {"directory": str(trial), "seconds": times, "generation": report}


def compare(package, installation, lift=False):
    files = update_files(package)
    profile = json.loads((ROOT / "scripts/windows/profile.json").read_text(encoding="utf-8"))
    old = (installation / "Focom.exe").read_bytes()
    new = files["Common/Resource/Focom.exe"]
    base = (installation / "Resource/forcecommand/forcecommand.rpk").read_bytes()
    if digest(base) != "5163e7d3481c780eddfbeab382a7a88cb9cd998f895a60238feab50c1e125ed5":
        raise ValueError("Expected the retail Force Commander archive")
    before = inventory(base)
    after = inventory(files["Common/Resource/forcecommand/fcv1p1.rpk"])
    code = code_delta(old, new, profile)
    result = {
        "code": code,
        "saves_and_profiles": saves(installation),
        "overridden_hooks": script_hooks(before, after),
        "files": {key: digest(value) for key, value in files.items()},
        "retail_count": len(before),
        "update_count": len(after),
        "new_paths": sorted(after.keys() - before.keys()),
        "size_changes": sum(before[k][1] != after[k][1] for k in before.keys() & after.keys()),
        "changed": {k: {"retail": before.get(k), "update": entry}
                    for k, entry in after.items() if k not in before or before[k][2] != entry[2]},
    }
    if lift:
        result["trial"] = trial_lift(new, code, profile)
    return result


if __name__ == "__main__":
    sys.path.insert(0, str(ROOT / "local/python"))
    from verify_install import verify_startup_paths

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("installation", type=Path)
    parser.add_argument("--trial-lift", action="store_true",
                        help="generate C in a new local directory without installing or running the game")
    args = parser.parse_args()
    # A copied INI can still point GameFiles and Players at the live game.
    verify_startup_paths(args.installation.resolve(), args.installation / "Focom.ini")
    print(json.dumps(compare(args.package, args.installation, args.trial_lift), indent=2))
