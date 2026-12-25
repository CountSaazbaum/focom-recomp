"""Optional, profile-directed transforms on the PE32 lifter's C output.

The generator and the standalone build step share this implementation. The
profile keys are guest addresses, values are hashes of complete LF-normalized
function definitions. Never edit generated sources in place.
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re

PASSES = ("context", "flags", "x87")
FUNCTION = re.compile(r"^void sub_([0-9A-F]{8})\(void\) \{\n.*?^\}", re.M | re.S)
PROLOGUE = "    RECOMP_REGS_LOCALS"
CONTEXT = """#ifdef RECOMP_CACHED_REGS
    RECOMP_CACHED_REGS
#else
    RECOMP_REGS_LOCALS
#endif"""

# Only recognize pure, unconditional assignments. The allowlist deliberately
# excludes memory, host callbacks, flag readers, compound operators and shifts.
REG = r"e(?:ax|bx|cx|dx|si|di|sp|bp)"
ATOM = rf"(?:{REG}|(?:0x[0-9a-fA-F]+|[0-9]+)u?)"
PAIR = re.compile(rf"_flag_a = \(uint32_t\)\({ATOM}\); _flag_b = \(uint32_t\)\({ATOM}\);")
VALUE = re.compile(rf"{REG} = {ATOM}(?: (?:\+|-|&|\||\^) {ATOM})?;")
KIND = re.compile(r"_flag_k = FK_(?:ADD|CMP|TEST);")
CARRY = {
    "_cf = (uint32_t)CMP_B(_flag_a, _flag_b);",
    "_cf = (uint32_t)((uint32_t)(_flag_a + _flag_b) < (uint32_t)_flag_a);",
}


def dead_flags(code, counts):
    """Track dead fields backwards. Every unrecognized line is a barrier."""
    dead = set()
    keep = []
    for line in reversed(code.split("\n")):
        stmt = line.split("/*", 1)[0].strip()
        reads = ()
        if PAIR.fullmatch(stmt):
            writes = {"a", "b"}
        elif KIND.fullmatch(stmt):
            writes = {"kind"}
        elif stmt in CARRY or stmt == "_cf = 0;":
            writes = {"carry"}
            if stmt in CARRY:
                reads = ("a", "b")
        else:
            if not VALUE.fullmatch(stmt):
                dead.clear()
            keep.append(line)
            continue
        if writes <= dead:
            counts["flags"] += 1
            continue
        dead.update(writes)
        dead.difference_update(reads)
        keep.append(line)
    return "\n".join(reversed(keep))


# Exactly fld st(0), fmul m32, fstp m32. No live branch target, intervening
# operation, implicit helper, or integer shadow use is permitted.
ADDR = rf"{REG}(?: \+ (?:{ATOM}(?: \* [1248])?|\(-0x[0-9A-Fa-f]+\)))*"
COMMENT = r" /\* 0x[0-9A-Fa-f]{8}: [^*\n]*(?:\*[0-9][^*\n]*)? \*/"
DUP = re.compile(
    r"^    \{ double _v = _ST\(0\); int64_t _s = _STI\(0\); fp_push\(_v\); _STI\(0\) = _s; \}"
    + COMMENT + r"\n    _ST\(0\) \*= \(double\)\*\(float\*\)ADDR\(("+ADDR+r")\);"
    + COMMENT + r"\n    \{ float _v = \(float\)fp_pop\(\); \*\(float\*\)ADDR\(("+ADDR+r")\) = _v; \}"
    + COMMENT + "$", re.M)


def optimize(code, profile, passes=PASSES, counts=None):
    if counts is None:
        counts = Counter()
    unknown = set(passes) - set(PASSES)
    if unknown:
        raise ValueError(f"Unknown PE32 passes: {sorted(unknown)}")

    def replace(match):
        body, va = match[0], match[1]
        if va not in profile:
            return body
        if hashlib.sha256(body.encode()).hexdigest() != profile[va]:
            counts["mismatch"] += 1
            return body
        if body.splitlines().count(PROLOGUE) != 1 or "#" in body:
            counts["unsupported"] += 1
            return body
        counts["matched"] += 1
        if "flags" in passes:
            body = dead_flags(body, counts)
        if "x87" in passes:
            def multiply(m):
                counts["x87"] += 1
                return ("#ifdef RECOMP_X87_DUP_MUL_STORE\n"
                        f"    RECOMP_X87_DUP_MUL_STORE(({m[1]}), ({m[2]}));\n"
                        "#else\n" + m[0] + "\n#endif")
            body = DUP.sub(multiply, body)
        if "context" in passes:
            counts["context"] += 1
            body = body.replace("\n"+PROLOGUE+"\n", "\n"+CONTEXT+"\n", 1)
        return body

    return FUNCTION.sub(replace, code)


def load_profile(path):
    profile = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(profile, dict) or not all(
            re.fullmatch("[0-9A-F]{8}", key) and isinstance(value, str)
            and re.fullmatch("[0-9a-f]{64}", value) for key, value in profile.items()):
        raise ValueError("Expected {uppercase PE32 address: lowercase SHA-256}")
    return profile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--profile", required=True, type=load_profile)
    parser.add_argument("--passes", nargs="+", choices=PASSES, default=PASSES)
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--only", nargs="+", help="Subset of profile keys in this chunk")
    args = parser.parse_args()
    if args.source.resolve() == args.output.resolve():
        parser.error("Use a separate output file")
    if args.only:
        if not set(args.only) <= args.profile.keys():
            parser.error("Requested function missing from profile")
        args.profile = {va: args.profile[va] for va in args.only}
    counts = Counter()
    result = optimize(args.source.read_text(encoding="utf-8"), args.profile, args.passes, counts)
    print(args.source.name, dict(counts))
    if args.strict and counts["matched"] != len(args.profile):
        parser.error("Missing, unsupported or changed profiled function")
    args.output.write_text(result, encoding="utf-8")


if __name__ == "__main__":
    main()
