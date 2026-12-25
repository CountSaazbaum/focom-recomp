# =============================================================================
# Star Wars: Force Commander - static recompilation
#
#   1. py -3 ../tools/tools/disasm/disasm32.py game/Focom.exe -o analysis/functions.json
#   2. py -3 gen_imports.py        # -> src/runtime/imports_gen.c
#   3. py -3 run_lift.py           # -> src/recomp/gen/
#   4. cmake -B build -G Ninja && cmake --build build
#   5. build/focom game/Focom.exe --run
# =============================================================================
cmake_minimum_required(VERSION 3.20)
project(focom C)

set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

file(GLOB GEN_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/recomp/gen/recomp_*.c")
if(NOT GEN_SOURCES)
  message(FATAL_ERROR "src/recomp/gen is empty -- run `py -3 run_lift.py` first")
endif()

option(FOCOM_HOT_LIFT "Use checked local x87 expressions in profiled functions" ON)
if(FOCOM_HOT_LIFT AND MSVC)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(hot_script "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/windows/hot_lift.py")
  foreach(chunk 0045 0048 0049 0053)
    set(original "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen/recomp_${chunk}.c")
    set(fast "${CMAKE_CURRENT_BINARY_DIR}/hot_${chunk}.c")
    add_custom_command(OUTPUT "${fast}"
      COMMAND "${Python3_EXECUTABLE}" -B "${hot_script}" "${original}" "${fast}"
      DEPENDS "${original}" "${hot_script}" VERBATIM)
    list(REMOVE_ITEM GEN_SOURCES "${original}")
    list(APPEND GEN_SOURCES "${fast}")
  endforeach()
  set(chunk36 "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen/recomp_0036.c")
  set(selected36 "${CMAKE_CURRENT_BINARY_DIR}/selected_0036.c")
  set(selector "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/windows/optimize_chunk.py")
  add_custom_command(OUTPUT "${selected36}"
    COMMAND "${Python3_EXECUTABLE}" -B "${selector}" "${chunk36}" "${selected36}"
    DEPENDS "${chunk36}" "${selector}" VERBATIM)
  list(REMOVE_ITEM GEN_SOURCES "${chunk36}")
  list(APPEND GEN_SOURCES "${selected36}")
endif()

set(GL40_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/render/gl40/texture_upload.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/render/gl40/wgl_context.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/render/gl40/guest_geometry.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/render/gl40/guest_draw.c
)

if(WIN32)
  include("${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/windows/display.cmake")
endif()

option(FOCOM_TRACE "Record a ring buffer of lifted function entries" OFF)
option(FOCOM_THREAD_CPU "Use native Windows TLS for guest registers and specialize trace entries" ON)
if(MSVC AND FOCOM_THREAD_CPU)
  include("${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/windows/guest.cmake")
endif()

add_executable(focom
  src/runtime/recomp_runtime.c
  src/runtime/imports_gen.c
  src/runtime/shims_impl.c
  src/runtime/crt_shims.c
  src/runtime/stl_shims.c
  src/runtime/ddraw_shims.c
  src/runtime/movie_windows.c
  src/runtime/raster.c
  ${GL40_SOURCES}
  ${CMAKE_SOURCE_DIR}/../tools/runtime/recomp32/image_loader.c
  ${CMAKE_SOURCE_DIR}/../tools/runtime/recomp32/recomp_trace.c
  ${GEN_SOURCES}
)

set_property(SOURCE src/runtime/ddraw_shims.c src/runtime/crt_shims.c src/runtime/shims_impl.c src/runtime/movie_windows.c APPEND PROPERTY INCLUDE_DIRECTORIES
  "${CMAKE_CURRENT_SOURCE_DIR}/../../src/platform")
set_property(SOURCE src/runtime/recomp_runtime.c APPEND PROPERTY INCLUDE_DIRECTORIES
  "${CMAKE_CURRENT_SOURCE_DIR}/../../src/guest_runtime")

# recomp_types.h comes from the toolbox, not a fork of it.
target_include_directories(focom PRIVATE
  src/runtime
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/guest_runtime
  src/recomp/gen
  ${CMAKE_CURRENT_SOURCE_DIR}/../../src/render/gl40
  ${CMAKE_SOURCE_DIR}/../tools/runtime/recomp32
)

# RECOMP_RETADDR=0u: a benign dummy return address, so a stack imbalance during
# bring-up cannot turn 0xDEAD0000 into a multi-gigabyte size argument.
target_compile_definitions(focom PRIVATE RECOMP_RETADDR=0u)

# The target wants 0x00400000..0x00C00000 for its own image, stack and heap, so
# the host must not be linked anywhere near there. A 64-bit host maps the 32-bit
# VAs 1:1 through (uintptr_t) casts and g_mem_base stays 0.
if(MSVC)
  target_link_options(focom PRIVATE /BASE:0x140000000 /FIXED:NO /STACK:0x1000000)
  # MSVC 19.52 spends over 30 minutes optimizing this single lifted unit.
  set_property(SOURCE src/recomp/gen/recomp_0036.c
               APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Release>:/Od>")
  target_compile_options(focom PRIVATE /W3 /wd4101 /wd4102 /wd4244 /wd4245
                                       /wd4305 /wd4306 /wd4311 /wd4312 /wd4996)
else()
  target_link_options(focom PRIVATE -Wl,--image-base,0x140000000
                                    -Wl,--stack,16777216)
  # Generated code trips a lot of benign warnings; the signal is in the lift
  # errors run_lift.py counts, not here.
  target_compile_options(focom PRIVATE
    # NOT -mno-sse: mingw's windows.h uses __builtin_ia32_sfence.
    -w -fno-strict-aliasing -fwrapv
    -Wno-unused-label -Wno-unused-variable)
endif()

target_link_libraries(focom PRIVATE gdi32 user32 winmm opengl32)

# Optional: per-function entry ring buffer, a poor-man's backtrace.
if(FOCOM_TRACE)
  target_compile_definitions(focom PRIVATE RECOMP_TRACE=1)
endif()
