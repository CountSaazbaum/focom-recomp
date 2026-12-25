"""Specialize the verified DE D3D7 submission in a build-only copy."""
import hashlib
from pathlib import Path
import sys

BODY_SHA = "d871b454649dac75d6f4ef7cbf47cc586f9d9140290cb7a19758764de1442321"


def transform(source, va="00770F00", first="00771042", last="0077111B", expected=BODY_SHA):
    start = source.find(f"void sub_{va}(void) {{")
    end = source.find("\n}", start) + 2
    body = source[start:end]
    if start < 0 or hashlib.sha256(body.encode()).hexdigest() != expected:
        print(f"Changed sub_{va}, keeping reference lift")
        return source
    # In check mode replay just the four setters, never a second draw.
    block = body[body.index(f"L_{first}:"):body.index(f"L_{last}:")]
    reference = """
static __declspec(noinline) void submit_reference(FocomCpu *focom_local) {
    uint32_t _flag_k, _flag_a, _flag_b, _cf;
""" + block + f"L_{last}:" + """
    return;
}
#include "submit_material.h"
"""
    body = body.replace("    RECOMP_REGS_LOCALS",
                        "    FocomCpu *const focom_local = focom_submit_context();", 1)
    body = body.replace(f"L_{first}:", f"L_{first}:" + """
    if (submit_materials(focom_local)) {
        RECOMP_FLAGS_IN();
        goto L_""" + last + """;
    }""", 1)
    print(f"sub_{va}: external CPU context and checked material submission")
    return source[:start] + reference + body + source[end:]


if __name__ == "__main__":
    src, dst = map(Path, sys.argv[1:])
    dst.write_text(transform(src.read_text(encoding="utf-8")), encoding="utf-8")
