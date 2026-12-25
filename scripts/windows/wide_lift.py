"""Widen the DE camera's visibility volume and the DirectInput limits, in build copies only."""
import hashlib
from pathlib import Path
import sys


def adapt(source, name, addresses=None, hashes=None):
    def address(retail):
        return addresses[retail] if addresses else retail

    if name == "recomp_0031":
        # Windows chooses the best offered mode for this requested size.
        # All three overlapping lifts need the same replacement for slot 3.
        dimensions = (("5C", "0x500u", "0066731A", "width"), ("60", "ecx", "00667322", "height"))
        for offset, old, va, field in dimensions:
            va = address(va)
            store = f"MEM32(esp + 0x{offset}) = "
            marker = f"; /* 0x{va}:"
            if source.count(store + old + marker) != 3:
                raise ValueError(f"Unexpected screen mode store at {va}")
            source = source.replace(store + old + marker, store +
                                    f"focom_mode.horizontal > 1.0f ? focom_mode.{field} : {old}" + marker)
        return '#include "wide_display.h"\n' + source
    if name == "recomp_0033":
        va, digest = "006794F0", "7c9a7881739f30adff7900d7e55ab49c5ccb153a51cdcf4b1453c0073e99819d"
    else:
        va, digest = "00782340", "b591a0bb826c282b95e621eac17c3aaf1ad8bc80a93a21d3a4c4a8cadb3a829a"
    va = address(va)
    if hashes:
        digest = hashes[va]
    start = source.index(f"void sub_{va}(void) {{")
    end = source.index("\n}", start)
    body = source[start:end]
    if hashlib.sha256(body.encode()).hexdigest() != digest:
        raise ValueError(f"Unexpected display adapter input at {va}")
    if va == address("00782340"):
        # The frustum rebuild uses the left/right tangents at +30/+34. Its
        # cached planes and bounding spheres need to include the new sides.
        # Restore the tangents for the original UI-space project/unproject pair.
        body = body.replace(f"L_{va}:", f"L_{va}:" + """
    ;
    uint32_t camera_base = ecx, saved_sides[2];
    if (focom_mode.horizontal > 1.0f) {
        float sides[2];
        memcpy(saved_sides, (void *)ADDR(camera_base + 0x30), sizeof saved_sides);
        memcpy(sides, saved_sides, sizeof sides);
        sides[0] *= focom_mode.horizontal;
        sides[1] *= focom_mode.horizontal;
        memcpy((void *)ADDR(camera_base + 0x30), sides, sizeof sides);
    }""")
        body = body.replace("    RECOMP_FLAGS_OUT(); esp += 4;", """    if (focom_mode.horizontal > 1.0f)
        memcpy((void *)ADDR(camera_base + 0x30), saved_sides, sizeof saved_sides);
    RECOMP_FLAGS_OUT(); esp += 4;""")
    else:
        # Keep the reference-space origin and scale for the HUD. Only the
        # game view can move past either horizontal edge into the new area.
        left = address("00679693")
        right = address("006796A7")
        body = body.replace(f"    ecx = MEM32(esi + 0x28); /* 0x{left}:", """    uint32_t extra_x = 0;
    if (focom_mode.horizontal > 1.0f && focom_world_input()) {
        uint32_t range = MEM32(esi + 0x30) - MEM32(esi + 0x28);
        extra_x = (uint32_t)(0.5f * range * (focom_mode.horizontal - 1.0f) + 0.5f);
    }
    ecx = MEM32(esi + 0x28) - extra_x; /* 0x""" + left + ":")
        body = body.replace(f"ecx = MEM32(esi + 0x30); /* 0x{right}:",
                            f"ecx = MEM32(esi + 0x30) + extra_x; /* 0x{right}:")
        if "- extra_x;" not in body or "+ extra_x;" not in body:
            raise ValueError(f"Missing mouse limits at {va}")
    return '#include "wide_display.h"\n' + source[:start] + body + source[end:]


if __name__ == "__main__":
    src, dest = map(Path, sys.argv[1:3])
    dest.write_text(adapt(src.read_text(encoding="utf-8"), sys.argv[3]), encoding="utf-8")
