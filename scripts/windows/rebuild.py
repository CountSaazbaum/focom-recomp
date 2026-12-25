"""Reproduce the Windows build from the pinned checkouts and an imported game."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PROFILE = json.loads((HERE / "profile.json").read_text(encoding="utf-8"))
PATCH = ROOT / "patches" / "windows-runtime.patch"
GEN_PATTERN = "recomp_[0-9][0-9][0-9][0-9].c"


def git(checkout):
    return ["git", "-c", f"safe.directory={checkout.as_posix()}", "-C", str(checkout)]


def verify_checkout(checkout, revision):
    head = subprocess.check_output(git(checkout) + ["rev-parse", "HEAD"], text=True).strip()
    if head != revision:
        raise ValueError(f"{checkout}: expected Git revision {revision}, got {head}")


def apply_runtime_patch(checkout):
    command = git(checkout) + ["apply"]
    if subprocess.run(command + ["--reverse", "--check", str(PATCH)], capture_output=True).returncode == 0:
        return
    subprocess.run(command + ["--check", str(PATCH)], check=True)
    subprocess.run(command + [str(PATCH)], check=True)


def verify_lift(checkout, generated):
    report_path = checkout / "analysis" / "phase3_codegen.json"
    report = json.loads(report_path.read_text(encoding="utf-8"))
    if report["errors"] or report["stubs"] or not report["lifted"]:
        raise ValueError(f"Unsuccessful or incomplete lift: {report_path}")
    if len(list(generated.glob(GEN_PATTERN))) != report["files"]:
        raise ValueError(f"Generated chunk count does not match {report_path}")


def repair_extents(checkout, generated, source):
    sys.path.insert(0, str(checkout))
    import run_lift

    info = run_lift.analyze_pe(str(checkout / "game" / "Focom.exe"))
    section = next(section for section in info.sections if section.name == ".text")
    offset = section.raw_offset
    machine_code = source[offset:offset + min(section.virtual_size, section.raw_size)]
    catalog = json.loads((checkout / "analysis" / "functions.json").read_text(encoding="utf-8"))
    aliases = {fn["address"] for fn in catalog["functions"] if fn["entry_kind"] == "alias"}
    dispatch = (generated / "recomp_dispatch.c").read_text(encoding="utf-8")
    addresses = {int(value, 16) for value in re.findall(r"\{ 0x([\dA-F]{8})u, sub_", dispatch)}
    decoder = run_lift.Cs(run_lift.CS_ARCH_X86, run_lift.CS_MODE_32)
    decoder.detail = True
    lifter = run_lift.Lifter(iat_map=run_lift.build_iat_map(info), lifted=addresses)
    replacements = {}
    for extent in PROFILE["extents"]:
        starts = addresses - aliases - {int(value, 0) for value in extent["interior"]}
        for value in extent["entries"]:
            address = int(value, 0)
            end, clean = run_lift.true_extent(
                decoder, machine_code, info.code_start, info.code_end,
                address, int(extent["upper"], 0), starts,
            )
            if address not in addresses or not clean or end != int(extent["end"], 0):
                raise ValueError(f"Lift validation failed at {value}, decoded end 0x{end:08X}")
            name = f"sub_{address:08X}"
            instructions, leaders = run_lift.linear_disassemble_function(
                decoder, machine_code, info.code_start, address, end,
            )
            function = run_lift.lift_function_linear(
                lifter, name, instructions, leaders, address,
            ).rstrip() + "\n"
            if address == 0x0069BC80:
                # The sound environment builder leaves the index absent for
                # an empty bank. Use the existing no-match exit in that case.
                lookup = "    ecx = MEM32(eax + esi * 4); /* 0x0069BCE0:"
                if function.count(lookup) != 1 or "\nL_0069C1E6:\n" not in function:
                    raise ValueError(f"Sound environment lookup changed at {value}")
                function = function.replace(
                    lookup, "    if (!eax || (int32_t)edi <= 0) goto L_0069C1E6;\n" + lookup,
                )
            replacements[name] = function

    alternatives = "|".join(replacements)
    body = re.compile(rf"^void ({alternatives})\(void\) \{{\n.*?^\}}\n", re.M | re.S)
    found = set()
    updates = {}

    def replace(match):
        name = match[1]
        if name in found:
            raise ValueError(f"Duplicate generated definition: {name}")
        found.add(name)
        return replacements[name]

    for chunk in sorted(generated.glob(GEN_PATTERN)):
        text = chunk.read_text(encoding="utf-8")
        updated = body.sub(replace, text)
        if updated != text:
            updates[chunk] = updated
    if found != replacements.keys():
        raise ValueError(f"Generated definitions missing: {sorted(replacements.keys() - found)}")
    for chunk, text in updates.items():
        temporary = chunk.with_suffix(".tmp")
        temporary.write_text(text, encoding="utf-8", newline="\n")
        temporary.replace(chunk)
    print(f"Verified {len(found)} corrected function bodies, updated {len(updates)} chunks.", flush=True)


def generate_lift(checkout, toolbox, generated, source, environment):
    python = [sys.executable, "-B"]
    if generated.resolve() != generated or generated.parent.resolve() != generated.parent:
        raise ValueError(f"Unexpected generated output location: {generated}")
    with tempfile.TemporaryDirectory(prefix="lift-", dir=generated.parent) as temp:
        staged = Path(temp) / "gen"
        previous = Path(temp) / "previous"
        inputs = (
            checkout / "analysis" / "functions.json",
            checkout / "analysis" / "phase3_codegen.json",
            checkout / "src" / "runtime" / "imports_gen.c",
        )
        previous_inputs = {path: path.read_bytes() if path.exists() else None for path in inputs}
        try:
            subprocess.run(
                python + [str(toolbox / "tools" / "disasm" / "disasm32.py"), "game/Focom.exe",
                          "-o", "analysis/functions.json"],
                cwd=checkout, env=environment, check=True,
            )
            subprocess.run(
                python + ["-c", "import gen_imports, sys; sys.exit(gen_imports.main())"],
                cwd=checkout, env=environment, check=True,
            )
            subprocess.run(
                python + ["run_lift.py", "--all", "--out", str(staged)],
                cwd=checkout, env=environment, check=True,
            )
            verify_lift(checkout, staged)
            repair_extents(checkout, staged, source)
            if generated.exists():
                generated.rename(previous)
            try:
                staged.rename(generated)
            except OSError:
                if previous.exists():
                    previous.rename(generated)
                raise
        except (OSError, ValueError, subprocess.SubprocessError):
            for path, data in previous_inputs.items():
                if data is None:
                    path.unlink(missing_ok=True)
                else:
                    path.write_bytes(data)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reuse-lift", action="store_true", help="validate and rebuild existing generated sources")
    args = parser.parse_args()
    local = ROOT / "local"
    checkout = (local / "forcecommander").resolve()
    toolbox = (local / "tools").resolve()
    verify_checkout(checkout, PROFILE["forcecommander"])
    verify_checkout(toolbox, PROFILE["pcrecomp"])
    from setup_pcrecomp import ensure_fork
    ensure_fork()
    source = (checkout / "game" / "Focom.exe").read_bytes()
    if hashlib.sha256(source).hexdigest() != PROFILE["exe_sha256"]:
        raise ValueError("The installed Focom.exe does not match this build profile.")
    environment = os.environ.copy()
    dependencies = local / "python"
    if dependencies.is_dir():
        environment["PYTHONPATH"] = str(dependencies)
        sys.path.insert(0, str(dependencies))
    apply_runtime_patch(checkout)
    generated = checkout / "src" / "recomp" / "gen"
    if args.reuse_lift:
        verify_lift(checkout, generated)
        repair_extents(checkout, generated, source)
    else:
        generate_lift(checkout, toolbox, generated, source, environment)
    subprocess.run([str(HERE / "build-msvc.cmd")], cwd=checkout, check=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        raise SystemExit(str(error)) from error
