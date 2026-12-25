"""Use MSVC's release flags on measured routines of the slow-to-build chunk."""
from pathlib import Path
import re
import sys


HOT = {
    "006A8260", "006ABDC0", "006ACBE0", "006A4920", "006A2D40",
    "006A6750", "006AC1D0", "006AB8D0", "006A2530", "006A8600", "006A4010",
}


def select(source):
    # Keep header functions and the remaining lifts unoptimized.
    # An empty option string with 'on' restores the command line flags.
    parts = ['#pragma optimize("", off)\n']
    first = 0
    active = False
    for match in re.finditer(r"^void sub_([0-9A-F]{8})\(void\) \{", source, re.M):
        state = match[1] in HOT
        if active != state:
            parts.append(source[first:match.start()])
            parts.append('#pragma optimize("", on)\n' if state else '#pragma optimize("", off)\n')
            first = match.start()
            active = state
    parts.append(source[first:])
    return "".join(parts)


if __name__ == "__main__":
    src, dst = map(Path, sys.argv[1:])
    dst.write_text(select(src.read_text(encoding="utf-8")), encoding="utf-8")
