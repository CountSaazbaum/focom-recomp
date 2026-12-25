"""Adapt the pinned pcrecomp header in the MSVC build directory only."""
from pathlib import Path
import re
import sys


def adapt(source):
    # Keep memory, the resolver, process configuration and the crash ring shared.
    # The x87 integer shadow and arithmetic flags need real TLS definitions in
    # one TU, rather than selectany data definitions in each generated chunk.
    fields = ("g_eax", "g_ebx", "g_st", "g_fp_top", "g_fpu_cw", "g_seg_cs",
              "g_fs_base", "g_gs_base", "g_es_base", "g_ds_base", "g_ss_base",
              "g_mm", "g_xmm", "g_mxcsr", "g_cur_func")
    for field in fields:
        pattern = rf"^extern RECOMP_HOSTDATA (?=\w+\s+{field}\b)"
        source, count = re.subn(pattern, "extern __declspec(thread) ", source, flags=re.M)
        if count != (2 if field == "g_cur_func" else 1):
            raise ValueError(f"Unexpected declaration for {field}")
    changes = {
        "RECOMP_WEAK uint32_t g_flag_k,": "extern __declspec(thread) uint32_t g_flag_k,",
        "RECOMP_WEAK uint32_t g_alias_entry;": "extern __declspec(thread) uint32_t g_alias_entry;",
        "RECOMP_SHARED_DATA int64_t g_st_i64[8] = {0};": "extern __declspec(thread) int64_t g_st_i64[8];",
        "#define RECOMP_ENTER(va) do { g_cur_func = (va); RECOMP_FLAGS_IN(); recomp_trace_enter(va); } while (0)":
            '#include "cpu_entry.h"',
    }
    for old, new in changes.items():
        if source.count(old) != 1:
            raise ValueError(f"Changed pcrecomp header near {old}")
        source = source.replace(old, new)
    declarations = []

    def collect(match):
        declaration = match[1]
        # xmm_t is defined later in the toolkit header.
        if declaration.startswith("xmm_t"):
            return match[0]
        if declaration not in declarations:
            declarations.append(declaration)
        return ""

    source = re.sub(r"^extern __declspec\(thread\) (.*);", collect, source, flags=re.M)
    members = ";\n    ".join(declarations)
    aliases = "\n".join(f"#define {name} (FOCOM_CPU.r_{name})"
                        for name in re.findall(r"\bg_\w+", members) if name not in ("g_st", "g_st_i64"))
    members = members.replace("g_st[8]", "g_st[40]").replace("g_st_i64[8]", "g_st_i64[40]")
    aliases += ("\n#define g_st (*(double (*)[8])(FOCOM_CPU.r_g_st + FOCOM_CPU.first))"
                "\n#define g_st_i64 (*(int64_t (*)[8])(FOCOM_CPU.r_g_st_i64 + FOCOM_CPU.first))")
    state = ("typedef struct {\n    unsigned first;\n    " + members.replace(" g_", " r_g_") +
             ";\n} FocomCpu;\nextern __declspec(thread) FocomCpu focom_cpu;\n"
             "#define FOCOM_CPU focom_cpu\n" + aliases + "\n")
    insert = source.index("/* Volatile (caller-saved)")
    source = source[:insert] + state + source[insert:]
    # Keep register aliases out of the toolkit's own parameter declarations.
    start = source.index("#define eax g_eax\n")
    end = source.index("#endif", start)
    regs = source[start:end]
    source = source[:start] + source[end:]
    end = source.rindex("#endif")
    suffix = ('#include "cpu_stack.h"\n#ifdef RECOMP_GENERATED_CODE\n' + regs +
              '#include "cpu_calls.h"\n#endif\n')
    return "#define FOCOM_THREAD_CPU 1\n" + source[:end] + suffix + source[end:]


if __name__ == "__main__":
    src, dst = map(Path, sys.argv[1:])
    updated = adapt(src.read_text(encoding="utf-8"))
    if not dst.exists() or dst.read_text(encoding="utf-8") != updated:
        dst.write_text(updated, encoding="utf-8")
