"""Prepare and build the isolated Windows 1.1 host from an audited full lift."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

import hot_lift
import submit_lift
import wide_lift
from rebuild import ROOT, HERE, verify_lift, verify_checkout, PROFILE


LOCAL = ROOT / "local"
RETAIL = LOCAL / "forcecommander"
GUEST = ROOT / "src/guest_runtime"
VA = json.loads((HERE / "update11-addresses.json").read_text())
HASH = json.loads((HERE / "update11-bodies.json").read_text())
sys.path[:0] = [str(LOCAL / "python"), str(LOCAL / "pcrecomp/tools/lift"),
                str(ROOT / "scripts/media")]
from verify_install import UPDATE_EXE
import optimize32


def write(path, data):
    if not path.exists() or path.read_text(encoding="utf-8") != data:
        path.write_text(data, encoding="utf-8", newline="\n")


def relocate(source):
    # Applicable only to our handwritten host code. Generated instructions
    # must keep their own addresses, including coincidentally equal constants.
    return re.sub(r"(?<=0x)[0-9A-F]{8}|(?<=sub_)[0-9A-F]{8}|(?<=native_)[0-9A-F]{8}",
                  lambda m: VA.get(m[0], m[0]), source)


def skirmish_saves(source):
    """Apply the same verified, per-handle overlay used for the hangar."""
    for marker, replacement in (
        ('#include "hangar.h"', '#include "hangar.h"\n#include "skirmish_save.h"\n#include "unit_grid.h"\nint focom_unit_grid, focom_selection_restore;'),
        ('unsigned char *hangar;', 'unsigned char *hangar, *pause, *grid;\n    int match_names;\n    uint32_t refresh[HUD_REFRESH_WORDS];'),
        ('set->hangar = malloc(FOCOM_HANGAR_BYTES);', '''set->pause = malloc(FOCOM_PAUSE_BYTES);
        set->match_names = read_script(source, set->pause, FOCOM_BRIEF_OFFSET, FOCOM_BRIEF_BYTES)
                        && focom_match_script(set->pause);
        if (!read_script(source, set->pause, FOCOM_PAUSE_OFFSET, FOCOM_PAUSE_BYTES) ||
            !focom_pause_script(set->pause)) {
            free(set->pause);
            set->pause = NULL;
        }
        fprintf(stderr, "[skirmish] pause controls %s\\n", set->pause ? "verified" : "unavailable");
        set->hangar = malloc(FOCOM_HANGAR_BYTES);'''),
        ('if (focom_mode.horizontal > 1.0f) {\n            unsigned char *script',
         '''const char *grid = getenv("FOCOM_UNIT_GRID");
        int expanded = grid && !strcmp(grid, "1");
        {
            unsigned char *script'''),
        ('for (unsigned i = 0; i < FOCOM_ROOM_COUNT; ++i) {\n                const FocomRoom',
         '''if (set->camera) {
                hud_prepare_refresh(set->refresh, script);
                set->grid = malloc(HUD_UNIT_BYTES + HUD_SET_BYTES);
                if (read_script(source, set->grid, HUD_UNIT_OFFSET, HUD_UNIT_BYTES) &&
                    read_script(source, script, HUD_BASE_OFFSET, HUD_BASE_BYTES) &&
                    hud_script(set->grid, script) &&
                    read_script(source, set->grid + HUD_UNIT_BYTES, HUD_SET_OFFSET, HUD_SET_BYTES) &&
                    focom_script_hash(set->grid + HUD_UNIT_BYTES, HUD_SET_BYTES) == 0x813e3d23u) {
                    hud_numbered_group(set->grid + HUD_UNIT_BYTES, expanded);
                    focom_unit_grid = expanded;
                    focom_selection_restore = 1;
                } else {
                    free(set->grid);
                    set->grid = NULL;
                }
            }
            fprintf(stderr, "[hud] unit grid %s\\n", !set->grid ? "unavailable" : expanded ? "4x15" : "2x7");
            if (focom_mode.horizontal <= 1.0f) set->camera = 0;
            for (unsigned i = 0; focom_mode.horizontal > 1.0f && i < FOCOM_ROOM_COUNT; ++i) {
                const FocomRoom'''),
        ('if (set->hangar && start <', '''if (set->grid && start < FOCOM_CAMERA_OFFSET + FOCOM_CAMERA_BYTES && end > FOCOM_CAMERA_OFFSET) {
        hud_restore(dest, start, size, set->refresh);
        if (focom_unit_grid) hud_limit(dest, start, size);
    }
    if (set->grid && start < HUD_SET_OFFSET + HUD_SET_BYTES && end > HUD_SET_OFFSET) {
        uint32_t first = start > HUD_SET_OFFSET ? start : HUD_SET_OFFSET;
        uint32_t last = end < HUD_SET_OFFSET + HUD_SET_BYTES ? (uint32_t)end : HUD_SET_OFFSET + HUD_SET_BYTES;
        memcpy(dest + (first - start), set->grid + HUD_UNIT_BYTES + (first - HUD_SET_OFFSET), last - first);
    }
    if (set->grid && focom_unit_grid && start < HUD_UNIT_OFFSET + HUD_UNIT_BYTES && end > HUD_UNIT_OFFSET) {
        uint32_t first = start > HUD_UNIT_OFFSET ? start : HUD_UNIT_OFFSET;
        uint32_t last = end < HUD_UNIT_OFFSET + HUD_UNIT_BYTES ? (uint32_t)end : HUD_UNIT_OFFSET + HUD_UNIT_BYTES;
        memcpy(dest + (first - start), set->grid + (first - HUD_UNIT_OFFSET), last - first);
    }
    if (set->match_names && start < FOCOM_NAME_TEST + 16 && end > FOCOM_NAME_TEST)
        focom_match_names(dest, start, size);
    if (set->pause && start < FOCOM_PAUSE_OFFSET + FOCOM_PAUSE_BYTES &&
        end > FOCOM_PAUSE_OFFSET) {
        uint32_t first = start > FOCOM_PAUSE_OFFSET ? start : FOCOM_PAUSE_OFFSET;
        uint32_t last = end < FOCOM_PAUSE_OFFSET + FOCOM_PAUSE_BYTES ?
                        (uint32_t)end : FOCOM_PAUSE_OFFSET + FOCOM_PAUSE_BYTES;
        memcpy(dest + (first - start), set->pause + (first - FOCOM_PAUSE_OFFSET), last - first);
    }
    if (set->hangar && start <'''),
        ('free(set->hangar);\n        memset(set,', 'free(set->grid);\n        free(set->pause);\n        free(set->hangar);\n        memset(set,'),
    ):
        if source.count(marker) != 1:
            raise ValueError(f"Check the GamePP overlay at {marker}")
        source = source.replace(marker, replacement)
    return source


def reuse_samples(source):
    start = source.index("static void miles_stop(")
    end = source.index("static void miles_reset(", start)
    source = source[:start] + '#include "miles_buffers.h"\n#include "miles_worker.h"\n\n' + source[end:]
    for before, after, count in (
        ("miles_stop(sample);\n    free(sample->pcm);\n    sample->pcm = NULL;",
         "miles_voice_stop(sample, 1);", 2),
        ("; miles_apply_controls(sample); }", "; miles_voice_controls(sample); }", 3),
    ):
        if source.count(before) != count:
            raise ValueError(f"Check Miles voice lifetime at {before}")
        source = source.replace(before, after)
    for before, after in (
        ("static int miles_readable(const void* ptr, size_t length) {",
         "static int miles_query_pages(const void* ptr, size_t length) {"),
        ("static uint32_t wave_u32(", '''/* The guest heap is committed read/write in one allocation at startup.
 * The allocator reuses blocks but never decommits pages. Avoid walking
 * the same virtual address range for every RIFF field and PCM payload. */
static int miles_readable(const void* ptr, size_t length) {
    uintptr_t p = (uintptr_t)ptr, end = (uintptr_t)ADDR(heap_next);
    if (p >= (uintptr_t)ADDR(HEAP_BASE) && p < end && length <= end - p) {
        if (audio_profiling) ++audio_stats.heap_checks;
        return 1;
    }
    LONGLONG start = audio_begin();
    int readable = miles_query_pages(ptr, length);
    audio_end(&audio_stats.pages, start);
    return readable;
}

static uint32_t wave_u32('''),
        ("audio_end(&audio_stats.miles, began);",
         r'''audio_miles_end(began, #name,                    \
            !strcmp(#name, "ail_start_sample") ? &audio_stats.play : \
            (!strcmp(#name, "ail_set_sample_file") ||      \
             !strcmp(#name, "ail_set_named_sample_file")) ? &audio_stats.wave : NULL);'''),
        ("DWORD bytes;\n    IDirectSoundBuffer* buffer;",
         "DWORD bytes, buffer_size;\n    unsigned reused;\n    struct MilesVoice *voice;\n    IDirectSoundBuffer* buffer;"),
        ("*link = driver->next;", "miles_voice_drain(driver->guest);\n    *link = driver->next;"),
        ("while (miles_drivers) miles_close_driver(&miles_drivers);",
         "while (miles_drivers) miles_close_driver(&miles_drivers);\n    miles_voice_shutdown();"),
        ("if (sample) miles_stop(sample);", "if (sample) miles_voice_stop(sample, 0);"),
        ("HRESULT hr = miles_play(sample);\n        if (audio_profiling) {",
         "HRESULT hr = miles_voice_play(sample);\n        if (audio_profiling && (!mw_thread || FAILED(hr))) {"),
        ("if (sample && sample->buffer) IDirectSoundBuffer_GetStatus",
         """if (sample && sample->voice)
        status = InterlockedCompareExchange(&sample->voice->playing, 0, 0) ? DSBSTATUS_PLAYING : 0;
    else if (sample && sample->buffer) IDirectSoundBuffer_GetStatus"""),
        ("IDirectSound8_CreateSoundBuffer(device, &desc, &sample->buffer, NULL)",
         "miles_acquire(sample, device, &desc)"),
        ("if (FAILED(hr)) miles_stop(sample);",
         "if (FAILED(hr)) { sample->buffer_size = 0; miles_stop(sample); }"),
    ):
        if source.count(before) != 1:
            raise ValueError(f"Check Miles sample handling at {before}")
        source = source.replace(before, after)
    return source


def movie_visibility(source):
    """Keep the last game blit from hiding the next film after its first swap."""
    for before, after in (
        ("static int direct_visible;", """static volatile LONG direct_visible;
#define FOCOM_APPLY_VISIBILITY (WM_APP + 1)"""),
        ("launcher=%lu direct=%d", "launcher=%lu direct=%ld"),
        ("    if (m == WM_NCHITTEST) return HTTRANSPARENT;", """    if (m == FOCOM_APPLY_VISIBILITY) {
        /* A worker can post while the owner waits. Apply the latest request,
           never a queued SW_HIDE from the preceding scene. */
        ShowWindow(h, direct_visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        return 0;
    }
    if (m == WM_NCHITTEST) return HTTRANSPARENT;"""),
        ("""        ShowWindowAsync(drawable,visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        direct_visible = visible;""", """        LONG previous = InterlockedExchange(&direct_visible, visible);
        if (GetWindowThreadProcessId(drawable, NULL) == GetCurrentThreadId())
            ShowWindow(drawable, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        else if (!PostMessageW(drawable, FOCOM_APPLY_VISIBILITY, 0, 0))
            InterlockedCompareExchange(&direct_visible, previous, visible);"""),
        ("""        if (resize && ok)
            fprintf(stderr, "[smush] OpenGL movie""", r"""        if (resize && ok)
            fprintf(stderr, "[smush] Movie surface visible=%d requested=%ld\n",
                    IsWindowVisible(drawable), direct_visible);
        if (resize && ok)
            fprintf(stderr, "[smush] OpenGL movie"""),
    ):
        if source.count(before) != 1:
            raise ValueError("Check the Windows OpenGL visibility handoff")
        source = source.replace(before, after)
    return source


def runtime(tree):
    dest = tree / "src/runtime"
    write(dest / "movie_windows.c", (ROOT / "src/platform/movie_windows.c").read_text(encoding="utf-8"))
    write(dest / "unit_grid.h", (GUEST / "unit_grid.h").read_text(encoding="utf-8"))
    for path in (RETAIL / "src/runtime").iterdir():
        if path.name in ("imports_gen.c", "movie_windows.c") or path.suffix not in (".c", ".h"):
            continue
        data = relocate(path.read_text(encoding="utf-8"))
        if path.name == "shims_impl.c":
            # The portable link embeds the user's small and large icons in group 128.
            for function in ("RegisterClassA", "RegisterClassExA"):
                call = f"RET((uint32_t){function}(&wc));"
                if data.count(call) != 1:
                    raise ValueError("Check window class registration")
                icons = "wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(128));\n    "
                if function == "RegisterClassExA":
                    icons += ("wc.hIconSm = (HICON)LoadImageA(wc.hInstance, MAKEINTRESOURCEA(128), "
                              "IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);\n    ")
                data = data.replace(call, icons + call)
        if path.name == "recomp_runtime.c":
            data = movie_visibility(data)
            data = data.replace('#include "command_points.h"', '#include "command_points_11.h"')
            # Returning from a briefing can leave the WGL child hidden behind
            # a GDI menu. Only the owner can show it synchronously before it
            # starts waiting for SMUSH. Intros have no WGL pixel format yet.
            movie = 'if (drawable && direct_visible && owner == GetCurrentThreadId() && getenv("FOCOM_MOVIE_GDI")) {'
            if data.count(movie) != 1:
                raise ValueError("Check movie window handoff before starting the SMUSH worker")
            data = data.replace(movie, '''if (drawable && parent && owner == GetCurrentThreadId() &&
        GetParent(drawable) == parent && !getenv("FOCOM_MOVIE_GDI") &&
        (!direct_visible || !IsWindowVisible(drawable))) {
        HDC dc = GetDC(drawable);
        int ready = dc && GetPixelFormat(dc) != 0;
        if (dc) ReleaseDC(drawable, dc);
        if (ready) {
            InterlockedExchange(&direct_visible, 1);
            ShowWindow(drawable, SW_SHOWNOACTIVATE);
            if (!IsWindowVisible(drawable)) InterlockedExchange(&direct_visible, 0);
            fprintf(stderr, "[smush] Restored OpenGL movie surface visible=%ld\\n", direct_visible);
        }
    } else ''' + movie)
            # Windows can deliver the F12 debugger break on a system thread
            # without a TLS block. Never read emulated registers there. Leave
            # breakpoint handling to the debugger and the normal SEH chain.
            handler = 'static LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {'
            if data.count(handler) != 1:
                raise ValueError("Check the Windows exception handler")
            data = data.replace(handler, handler + '''
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT)
        return EXCEPTION_CONTINUE_SEARCH;''')
            dispatch = 'static recomp_func_t dispatch_override(uint32_t va) {'
            points = 'if (va == GAMEPP_ARRAY_ACCESS && g_unlimited_cp) return focom_command_points;'
            if data.count(dispatch) != 1 or data.count(points) != 1:
                raise ValueError("Check GamePP HUD array dispatch")
            data = data.replace(dispatch, '#include "unit_grid_vm.h"\n\n' + dispatch)
            data = data.replace(points, '''if (va == GAMEPP_ARRAY_ACCESS) return hud_array_access;
    if (va == GAMEPP_RECT_ACCESS) return hud_rect_access;''')
        if path.name == "raster.c":
            signature, allocation = "uint32_t raster_draw(", "    rvert_t small[96];"
            if data.count(signature) != 1 or data.count(allocation) != 1:
                raise ValueError("Check raster bounds placement")
            data = data.replace(signature, '#include "draw_bounds.h"\n\n' + signature)
            data = data.replace(allocation, '''    if (st && st->bounds_only &&
        draw_interior_bounds(prim, fvf, v, stride, nvert, idx, nidx, wvp, &viewport, &clip, st))
        return 0;

''' + allocation)
        if path.name == "ddraw_shims.c":
            report = "audio_report(frame, count, 1000.0 / g_frame_frequency.QuadPart);"
            if data.count(report) != 1:
                raise ValueError("Check Miles worker statistics handoff")
            data = data.replace(report, "extern void miles_worker_report(unsigned, double);\n"
                                "        miles_worker_report(frame, 1000.0 / g_frame_frequency.QuadPart);\n        " + report)
        if path.name == "stl_shims.c":
            data += r'''
#include "splash_title.h"

/* The text command owns this temporary string. Use the same allocation
 * and release rules as the original MSVC string, including shared buffers. */
void focom_opening_caption(uint32_t object, uint32_t *box) {
    uint32_t length;
    const char *text = s_src(object, &length);
    char caption[128];
    int n = focom_splash_title(text, length, box, getenv("FOCOM_RECOMP_VERSION"),
                               caption, sizeof caption);
    if (n) {
        s_assign(object, caption, (uint32_t)n);
        if (box[1] == 2000) fprintf(stderr, "[splash] %s\n", caption);
    }
}
'''
        if path.name == "crt_shims.c":
            marker = 'if (_stricmp(name, "forcecommand.rpk")) return;'
            if data.count(marker) != 1:
                raise ValueError("Check GamePP resource handling")
            data = data.replace(marker, marker.replace("forcecommand.rpk", "fcv1p1.rpk"))
            data = reuse_samples(skirmish_saves(data))
        write(dest / path.name, data)
    # All patched 1.1 members are supplied by fcv1p1.rpk. The runtime verifies
    # the complete member before changing operands in the guest read buffer.
    replacements = {
        "245302260": "3901936", "faa97e47": "f51b4525",
        "102162321": "8303320", "166675": "166779", "16453512": "1cebe1c1",
        "250817657": "4176712", "1d49b1e7": "4a55f172",
        "120724544": "1703712", "fe9a1a2b": "78c37eca",
        "243636531": "3954901", "699fc824": "f45547b4",
        "139848134": "1675815", "6d8eaa12": "fe551ef2",
    }
    # FrontEnd adds two words. Finance adds scratch Space before the
    # team balances. Keep the offline checks and team selection intact.
    points = (GUEST / "command_points.h").read_text(encoding="utf-8")
    for key, old, new in (("CP_OPENING_WORDS", 2128, 2130),
                          ("CP_FINANCE_WORDS", 160, 161),
                          ("CP_FIRST_BALANCE", 146, 147)):
        if points.count(f"{key} = {old},") != 1:
            raise ValueError(f"Check the 1.1 layout for {key}")
        points = points.replace(f"{key} = {old},", f"{key} = {new},")
    write(dest / "command_points_11.h", points)
    write(dest / "skirmish_save.h", (GUEST / "skirmish_save.h").read_text(encoding="utf-8"))
    for name in ("hangar.h", "wide_input.h"):
        data = (GUEST / name).read_text(encoding="utf-8")
        for before, after in replacements.items():
            data = data.replace(before, after)
        if name == "wide_input.h":
            # The first two operands precede a 104-byte insertion.
            data, count = re.subn(r"(?<=\{)0x[12][0-9a-f]{4}(?=,)",
                                  lambda m: hex(int(m[0], 16) + 104), data)
            if count != 12:
                raise ValueError("Check the 1.1 edge scroll operands")
        write(dest / name, data)


def repair(tree, addresses):
    sys.path.insert(0, str(tree))
    import run_lift
    info = run_lift.analyze_pe(str(tree / "game/Focom.exe"))
    section = next(s for s in info.sections if s.name == ".text")
    image = (tree / "game/Focom.exe").read_bytes()
    code = image[section.raw_offset:section.raw_offset + section.raw_size]
    catalog = json.loads((tree / "analysis/functions.json").read_text())
    starts = addresses - {f["address"] for f in catalog["functions"] if f["entry_kind"] == "alias"}
    decoder = run_lift.Cs(run_lift.CS_ARCH_X86, run_lift.CS_MODE_32)
    decoder.detail = True
    lifter = run_lift.Lifter(iat_map=run_lift.build_iat_map(info), lifted=addresses)
    result = {}
    # The skirmish results path crosses 0x498D00 in the middle of
    # mov [esp+1Ch], esi at 0x498CFE. Its epilogue ends at 0x4995B2.
    for va, size, upper in [(0x00498720, 3730, 3744),
                            (0x006C60C0, 261, 272),
                            (0x0048C550, 15681, 15728), (0x00532780, 172, 176),
                            (0x006AFFD0, 308, 320),
                            (0x007360A0, 524, 528), (0x0069FF60, 928, 960),
                            (0x006BAB40, 1227, 1232), (0x006A0510, 6661, 6672),
                            (0x004BD490, 5802, 5808),
                            (0x006BFF60, 348, 352), (0x006C00C0, 1440, 1440),
                            (0x0071FE30, 670, 672), (0x00755620, 4049, 4064),
                            (0x0077D460, 1100, 1104), (0x0077FD70, 1446, 1456)]:
        # The complete verified span can contain spurious dispatch entries.
        # Exclude them only for this traversal, keeping all aliases callable.
        interior = {a for a in starts if va < a < va + size}
        end, clean = run_lift.true_extent(decoder, code, info.code_start, info.code_end,
                                           va, va + upper, starts - interior)
        if va not in addresses or not clean or end != va + size:
            raise ValueError(f"Unexpected extent at {va:08X}: {end:08X}")
        insns, leaders = run_lift.linear_disassemble_function(decoder, code, info.code_start, va, end)
        result[f"{va:08X}"] = run_lift.lift_function_linear(
            lifter, f"sub_{va:08X}", insns, leaders, va).rstrip()
    return result


def adapt_formation(source):
    # Keep the original rotation, spacing and terrain checks. Only the
    # two formation operands and the final world position need adapting.
    for axis, address in enumerate(("849D00", "849D40")):
        operand = f"*(float*)ADDR(eax + 0x{address})"
        if source.count(operand) != 1:
            raise ValueError("Check the 1.1 formation table")
        source = source.replace(operand,
            f"focom_formation_axis((const float*)ADDR(0x{address}), eax, {axis})")
    check = "    RECOMP_CALL(sub_00594D00); /* 0x0059369C:"
    if source.count(check) != 1:
        raise ValueError("Check the 1.1 formation destination")
    source = source.replace(check, """    {
        uint32_t terrain = MEM32(ebx);
        float *position = (float*)ADDR(esi);
        position[0] = focom_formation_bound(position[0], *(float*)ADDR(terrain + 12));
        position[2] = focom_formation_bound(position[2], *(float*)ADDR(terrain + 16));
    }
""" + check)
    return '#include "unit_grid.h"\n' + source


def adapt(tree, gen):
    dispatch = (gen / "recomp_dispatch.c").read_text(encoding="utf-8")
    entries = re.findall(r"\{ 0x([A-F0-9]{8})u, sub_", dispatch)
    if len(set(entries)) != 39247 or "focom_entry_va = 0x0056F5D6u" not in dispatch:
        raise ValueError("Unexpected update dispatch table")
    chunks = {key: i // 400 for i, key in enumerate(entries)}
    fixed = repair(tree, {int(key, 16) for key in entries})
    dest = tree / "src/recomp/update"
    dest.mkdir(exist_ok=True)
    entry = relocate((GUEST / "cpu_entry.h").read_text())
    hooks = set(re.findall(r"0x([0-9A-F]{8})u", entry))
    predicate = entry[entry.index("#define FOCOM_HAS_HOOK"):entry.index("#define RECOMP_ENTER")]
    native = {VA[k]: HASH[VA[k]] for k in hot_lift.NATIVE}
    bodies = {VA[k]: HASH[VA[k]] for k in hot_lift.BODIES}
    context = {VA[k] for k in hot_lift.CONTEXT}
    keep = {VA[k] for k in hot_lift.KEEP_SHUFFLE}
    profiles = json.loads((HERE / "update11-passes.json").read_text())
    targets = set(fixed) | hooks | set(HASH) | set(profiles["profile"]) | set(profiles["context"]) | {"0069C730", "00622C30", "005933A0"}
    files = {chunks[v] for v in targets} | {32}
    rules = []
    for idx in sorted(files):
        name = f"recomp_{idx:04d}.c"
        source = (gen / name).read_text(encoding="utf-8")
        for va, body in fixed.items():
            if chunks[va] == idx:
                start = source.index(f"void sub_{va}(void) {{")
                source = source[:start] + body + source[source.index("\n}", start) + 2:]
        if idx == chunks["005933A0"]:
            source = adapt_formation(source)
        if idx == chunks["00622C30"]:
            # Opening.gtx draws the shadow and foreground as two text commands.
            # At this point EAX is the temporary string and ESP+3C is the
            # local rectangle, before either is passed to the renderer.
            label = "    ebp = eax; /* 0x00622D81: mov ebp, eax */"
            if source.count(label) != 1 or "/* 0x00622D7C: call 0x5af800 */" not in source:
                raise ValueError("Check the 1.1 opening text command")
            source = source.replace(label, '''    if (MEM32(esp + 0x40) == 2000 || MEM32(esp + 0x40) == 2005) {
        extern void focom_opening_caption(uint32_t, uint32_t *);
        focom_opening_caption(eax, (uint32_t *)ADDR(esp + 0x3c));
    }
''' + label)
        if idx == chunks["0069C730"]:
            lookup = "    ecx = MEM32(eax + esi * 4); /* 0x0069C790:"
            if source.count(lookup) != 1 or "\nL_0069CC96:\n" not in source:
                raise ValueError("Changed sound bank lookup")
            source = source.replace(lookup, "    if (!eax || (int32_t)edi <= 0) goto L_0069CC96;\n" + lookup)
        if any(chunks[v] == idx for v in hooks):
            source = source.replace('#include "recomp_funcs.h"',
                                    '#include "recomp_funcs.h"\n#undef FOCOM_HAS_HOOK\n' + predicate, 1)
        if idx in {chunks[k] for k in (*native, *bodies)}:
            source = hot_lift.transform(source, native, bodies, context, keep)
            if idx == chunks["00784A60"]:
                for old in hot_lift.NATIVE:
                    source = f"#define native_{VA[old]} native_{old}\n" + source
        if idx == chunks["007719D0"]:
            source = submit_lift.transform(source, "007719D0", "00771B12", "00771BEB", HASH["007719D0"])
        if idx in (32, 34, 55):
            mode = {32: "recomp_0031", 34: "recomp_0033", 55: "recomp_0053"}[idx]
            source = wide_lift.adapt(source, mode, VA, HASH)
        for kind, profile in profiles.items():
            subset = {k: v for k, v in profile.items() if chunks[k] == idx}
            if not subset:
                continue
            counts = Counter()
            passes = optimize32.PASSES if kind == "profile" else ("context",)
            source = optimize32.optimize(source, subset, passes, counts)
            if counts["matched"] != len(subset):
                raise ValueError(f"Unexpected {kind} pass for {name}: {counts}")
            if '#include "profile32.h"' not in source:
                source = '#include "profile32.h"\n' + source
        write(dest / name, source)
        rules.append(f'list(REMOVE_ITEM GEN_SOURCES "${{CMAKE_SOURCE_DIR}}/src/recomp/gen/{name}")')
        rules.append(f'list(APPEND GEN_SOURCES "${{CMAKE_SOURCE_DIR}}/src/recomp/update/{name}")')
    return "\n".join(rules)


def prepare(tree):
    if tree.parent != LOCAL or tree == RETAIL or not tree.name.startswith("update11-"):
        raise ValueError("Expected a separate local/update11-* lift")
    verify_checkout(RETAIL, PROFILE["forcecommander"])
    verify_checkout(LOCAL / "tools", PROFILE["pcrecomp"])
    write_project(tree)


def write_project(tree):
    """Prepare a fresh, locally generated tree, including portable build workspaces."""
    if hashlib.sha256((tree / "game/Focom.exe").read_bytes()).hexdigest() != UPDATE_EXE:
        raise ValueError("Not the supported 1.1 executable")
    gen = tree / "src/recomp/gen"
    verify_lift(tree, gen)
    rules = adapt(tree, gen)
    runtime(tree)
    cmake = (RETAIL / "CMakeLists.txt").read_text(encoding="utf-8")
    display = 'include("${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/windows/display.cmake")'
    if cmake.count(display) != 1:
        raise ValueError("Unexpected display build rules")
    cmake = cmake.replace("option(FOCOM_HOT_LIFT", "set(FOCOM_HOT_LIFT OFF)\noption(FOCOM_HOT_LIFT")
    cmake = cmake.replace(display, rules).replace("add_executable(focom\n",
        'add_executable(focom\n  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/guest_runtime/hot_context.c\n')
    write(tree / "CMakeLists.txt", cmake)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=LOCAL / "update11-lift")
    parser.add_argument("--prepare-only", action="store_true")
    args = parser.parse_args()
    directory = args.tree.resolve()
    prepare(directory)
    if not args.prepare_only:
        subprocess.run([str(HERE / "build-msvc.cmd")], cwd=directory, check=True)
