"""Specialize balanced x87 expressions in measured functions of the DE lift.

Never modify the generated checkout. A changed lift falls back to its unmodified body.
"""
import hashlib
from pathlib import Path
import re
import sys

NATIVE = {
    "00783F70": "21d50e7360db5768e18884d2f2803d1479ac32de2deb79f0f9b0da12caa66cef",
    "00784360": "d1db51889401796e0c3855460e929a2a00f784e9a1c3d393d20a22f0ddc8e9be",
}

BODIES = {
    "0071E880": "2ba3b81ae9d38dcb44851bb8c509b8d2505220804ec1856c095d0592d7205c44",
    "0071F420": "76c6958dbdb7067536268bffa527b73b40529d70965b8f645c3a9114d4587362",
    "007509A0": "237d1c5440a150ea99e4c8b8a0f1493a20b3359a490539696e53bde65ead6710",
    "00755280": "2678f8b2c8eef927ee920c87ee29ef6eb9c4bbb3e037946b3a76246295d94d98",
    "007854C0": "5b9776aad8d1c3596d34625deae960c025d706e1771ef566b435adaa21ebdf53",
    "00744070": "d875ac9951e7be8f9293a2d48d5dd8a140973a9593822739abdbc9b1886ae51b",
    "007526C0": "45a07b038b96c2d3fb7557f65fa69d958ee234c17b8f5e8093e1190972dd8d3b",
    "0077F280": "1e44e9cf44864ecfc3bcc0921b50a0ce12e492466a8f6be326e02e03fc160b31",
    "0077C940": "da968f815b6ba9e5445e29bbbf7df7a03bfd86b2c56c03d3345d33a087f01677",
}
CONTEXT = {"00744070", "00755280", "0077F280"}
CONTEXT_PROLOGUE = """#ifdef FOCOM_THREAD_CPU
    extern FocomCpu *focom_hot_context(void);
    FocomCpu *const focom_local = focom_hot_context();
#else
    RECOMP_REGS_LOCALS
#endif"""
OP = re.compile(r"_ST(I?)\((\d+)\)|fp_pop\(\)|fp_push\(")
KEEP_SHUFFLE = {"0071EEBA", "0071EF93", "0071F527", "00750D4F", "00755FF6", "007560D6"}


def expression(lines, start, keep=KEEP_SHUFFLE):
    """Only use local slots when no live-in operand or outgoing value is needed."""
    # Multiple NaN operands can change the stored payload in this transform.
    location = re.search(r"/\* 0x([A-F0-9]+):", lines[start])
    if not location or location[1] in keep:
        return
    depth = peak = 0
    code = []
    for i in range(start, len(lines)):
        line = lines[i]
        if not line.startswith("    ") or re.search(r"goto |RECOMP_|return|sub_\w+\(|_fp_top|_st\[", line):
            return
        # Expand the macro before localizing its stack accesses. Reject other
        # implicit x87 helpers unless their stack effects are understood.
        line = re.sub(r"fp_xch\((\d+)\);",
                      r"{ double _t = _ST(0); _ST(0) = _ST(\1); _ST(\1) = _t; "
                      r"int64_t _ti = _STI(0); _STI(0) = _STI(\1); _STI(\1) = _ti; }", line)
        if re.search(r"\bfp_(?!push\(|pop\()", line):
            return
        pos, out = 0, ""
        for m in OP.finditer(line):
            out += line[pos:m.start()]
            pos = m.end()
            if m[0] == "fp_push(":
                if "_ST" in line[pos:] and "_STI(0) = _s" not in line[pos:]:
                    return
                out += f"v[{depth}] = ("
                depth += 1
                peak = max(peak, depth)
                if peak > 8:
                    return
            elif m[0] == "fp_pop()":
                depth -= 1
                if depth < 0:
                    return
                out += f"v[{depth}]"
            else:
                slot = depth - 1 - int(m[2])
                if slot < 0:
                    return
                out += ("shadow" if m[1] else "v") + f"[{slot}]"
        out += line[pos:]
        if "fp_push(" in line:
            out = out.replace(f"v[{depth-1}] = (", f"shadow[{depth-1}] = 0; v[{depth-1}] = (", 1)
        if out.strip().startswith("v[") and re.match(r"^v\[\d\];", out.strip()):
            out = out.replace(out.strip().split(";")[0]+";", "", 1)
        code.append(out)
        if not depth:
            # A bare fld/fstp can become a bitwise copy, skipping the
            # conversion that quiets a signaling NaN on the original path.
            if i == start + 1 and "fld dword ptr" in lines[start] and "fstp dword ptr" in line:
                return
            # The reference shuffle drops the deepest peak slots, including
            # their integer shadows, even on an otherwise balanced path.
            return i+1, ["    {", f"    double v[{peak}]; int64_t shadow[{peak}];", *code,
                         f"    memset(&_ST({8-peak}), 0, {peak} * sizeof(double));",
                         f"    memset(&_STI({8-peak}), 0, {peak} * sizeof(int64_t));", "    }"]


def specialize(body, keep=KEEP_SHUFFLE):
    lines = body.splitlines()
    result = []
    i = 0
    while i < len(lines):
        expr = expression(lines, i, keep) if lines[i].strip().startswith("fp_push(") else None
        if expr:
            i, code = expr
            result.extend(code)
        else:
            result.append(lines[i])
            i += 1
    return "\n".join(result)


def transform(source, native=NATIVE, bodies=BODIES, context=CONTEXT, keep=KEEP_SHUFFLE):
    for va, expected in native.items():
        first = source.find(f"void sub_{va}(void) {{")
        if first < 0:
            continue
        end = source.index("\n}", first)
        body = source[first:end]
        if hashlib.sha256(body.encode()).hexdigest() != expected:
            print(f"Changed sub_{va}, keeping reference lift")
            continue
        # Retain exactly one original function entry, including trace/flags.
        marker = f"    RECOMP_ENTER(0x{va}u);"
        cut = body.index(marker) + len(marker)
        reference = body.replace("void sub_", "static void original_", 1).replace(marker, "    RECOMP_FLAGS_IN();")
        fast = ('#include "native_geometry.h"\n' + reference + "\n}\n" + body[:cut]
                + f"\n    if (focom_check_camera) {{\n"
                + f"        camera_compare(0x{va}u, original_{va}, native_{va});\n"
                + f"    }} else if (!native_{va}()) original_{va}();")
        source = source[:first] + fast + source[end:]
        print(f"sub_{va}: native camera geometry")
    for va, expected in bodies.items():
        first = source.find(f"void sub_{va}(void) {{")
        if first < 0:
            continue
        end = source.index("\n}", first)
        body = source[first:end]
        if hashlib.sha256(body.encode()).hexdigest() != expected:
            print(f"Changed sub_{va}, keeping reference lift")
            continue
        fast = specialize(body, keep)
        if va in context:
            if fast.count("    RECOMP_REGS_LOCALS") != 1:
                raise ValueError(f"Unexpected register prologue in {va}")
            fast = fast.replace("    RECOMP_REGS_LOCALS", CONTEXT_PROLOGUE)
            print(f"sub_{va}: external CPU context")
        print(f"sub_{va}: localized {body.count('fp_push(')-fast.count('fp_push(')} pushes")
        source = source[:first] + fast + source[end:]
    if '#include "native_geometry.h"' in source:
        source = "#define FOCOM_CAMERA_METHODS 1\n" + source
    return source


if __name__ == "__main__":
    Path(sys.argv[2]).write_text(transform(Path(sys.argv[1]).read_text(encoding="utf-8")),encoding="utf-8")
