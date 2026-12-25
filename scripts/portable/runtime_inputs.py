"""Materialize the portable form of the existing Windows runtime shim."""
import re


def portable_crt(source):
    include = '#include "portable_settings.h"'
    if include not in source:
        start = source.index(" * The game keeps its settings in the registry")
        end = source.index("static HKEY reg_key(", start)
        source = source[:start] + " * Local game settings.\n */\n" + include + "\n" + source[end:]
        start = source.index("static const char* reg_subkey(")
        end = source.index("static void adv_RegOpenKeyExA(", start)
        source = source[:start] + source[end:]
        lookups = """    char path[512];
    const char* name = reg_subkey(reg_str(ARG(1)), path, sizeof path);"""
        if source.count(lookups) != 2:
            raise ValueError("Unexpected registry lookup")
        source = source.replace(lookups, "    const char* name = reg_str(ARG(1));")
        for old, new in (
            ("RegOpenKeyExA", "portable_open(reg_key(ARG(0)), name, &out, NULL)"),
            ("RegCreateKeyExA", "portable_open(reg_key(ARG(0)), name, &out, &disp)"),
            ("RegQueryValueExA", "portable_query(reg_key(ARG(0)), reg_str(ARG(1)), &type, data, ARG(5) ? &cb : NULL)"),
            ("RegSetValueExA", "portable_set(reg_key(ARG(0)), reg_str(ARG(1)), ARG(3), data, ARG(5))"),
            ("RegCloseKey", "portable_close(k)"),
        ):
            source, count = re.subn(r"(?<= = )" + old + r"\([^;]+?\);", new + ";", source)
            if count != 1:
                raise ValueError(f"Unexpected {old} call")
    if re.search(r"\bReg[A-Z]\w*\s*\(", source) or source.count(include) != 1:
        raise ValueError("Unexpected registry access in portable runtime")
    return source
