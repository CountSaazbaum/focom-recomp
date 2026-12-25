# Build the generated C with the MSVC ABI. Keep the platform runtime,
# diagnostics and linker on the configured Windows toolchain.
set(cpu_dir "${CMAKE_CURRENT_BINARY_DIR}/thread_cpu")
set(guest_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../src/guest_runtime")
set(toolkit "${CMAKE_SOURCE_DIR}/../tools/runtime/recomp32")
set(context_script "${CMAKE_CURRENT_LIST_DIR}/cpu_context.py")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(MAKE_DIRECTORY "${cpu_dir}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${context_script}" "${toolkit}/recomp_types.h")
execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${context_script}"
  "${toolkit}/recomp_types.h" "${cpu_dir}/recomp_types.h" COMMAND_ERROR_IS_FATAL ANY)
include_directories(BEFORE "${cpu_dir}")
# The trace TU lives next to the original header. Include the overlay first.
# Import stubs define RECOMP_GENERATED_CODE but have no lifted prologue.
# Load the host view of the same TLS block before that define, too.
set_property(SOURCE "${toolkit}/recomp_trace.c" src/runtime/imports_gen.c APPEND PROPERTY COMPILE_OPTIONS
  "/FI${cpu_dir}/recomp_types.h")

if(FOCOM_HOT_LIFT)
  set(submit_source "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen/recomp_0052.c")
  set(submit_copy "${CMAKE_CURRENT_BINARY_DIR}/submit_0052.c")
  set(submit_script "${CMAKE_CURRENT_LIST_DIR}/submit_lift.py")
  add_custom_command(OUTPUT "${submit_copy}"
    COMMAND "${Python3_EXECUTABLE}" -B "${submit_script}" "${submit_source}" "${submit_copy}"
    DEPENDS "${submit_source}" "${submit_script}" VERBATIM)
  list(REMOVE_ITEM GEN_SOURCES "${submit_source}")
  list(APPEND GEN_SOURCES "${submit_copy}")
endif()

find_program(FOCOM_CLANG_CL clang-cl)
option(FOCOM_PCRECOMP_OPT "Enable local pcrecomp profile passes for the Windows guest" ON)
option(FOCOM_PCRECOMP_CONTEXT "Cache the CPU context in profiled functions" ON)
option(FOCOM_EXTRA_CONTEXT "Extend context caching to the army replay profile" ON)
option(FOCOM_CONTEXT_PROBE "Log per-thread context getter call thresholds for validation" OFF)
option(FOCOM_PCRECOMP_FLAGS "Drop overwritten flag writes inside a basic block" ON)
option(FOCOM_PCRECOMP_X87 "Specialize profiled x87 multiply/store triples" ON)
if(FOCOM_CLANG_CL AND CMAKE_BUILD_TYPE STREQUAL "Release")
  set(profile_passes)
  if(FOCOM_HOT_LIFT AND FOCOM_PCRECOMP_OPT)
    foreach(pass context flags x87)
      string(TOUPPER "${pass}" upper)
      if(FOCOM_PCRECOMP_${upper})
        list(APPEND profile_passes "${pass}")
      endif()
    endforeach()
  endif()
  set(profile_tool "${CMAKE_SOURCE_DIR}/../pcrecomp/tools/lift/optimize32.py")
  set(profile_data "${CMAKE_CURRENT_LIST_DIR}/pcrecomp-profile.json")
  set(profile_recomp_0011 005127E0)
  set(profile_recomp_0038 006BFEB0)
  set(profile_hot_0049 007526C0)
  set(profile_recomp_0051 007651D0)
  set(profile_hot_0053 0077C940)
  set(context_data "${CMAKE_CURRENT_LIST_DIR}/pcrecomp-context.json")
  set(context_hot_0045 0071E880 0071F420)
  set(context_hot_0048 007408B0)
  set(context_hot_0049 0074F970 0075004C 007509A0 00752B10 00757BD0)
  set(context_hot_0053 00774C20 00776C50 00778390 00779E50 007854C0)
  set(context_recomp_0010 00506750)
  set(context_recomp_0013 005267D0)
  set(context_recomp_0022 00593480 00596250)
  set(context_recomp_0025 005DAD00)
  set(context_recomp_0034 0068DB40)
  set(context_recomp_0038 006BF7B0 006BF910)
  set(context_recomp_0040 006DB140)
  set(context_recomp_0046 0072E7A0 007319B0)
  set(context_recomp_0051 00762870 007628D0 00762980)
  set(context_selected_0036 006A4920 006A8260 006ABDC0)
  set(objects)
  foreach(input IN LISTS GEN_SOURCES)
    get_filename_component(name "${input}" NAME_WE)
    set(profile_flags)
    set(profile_headers)
    if(profile_passes AND DEFINED profile_${name})
      if(NOT EXISTS "${profile_tool}")
        message(FATAL_ERROR "Run python -B scripts/windows/setup_pcrecomp.py or use -DFOCOM_PCRECOMP_OPT=OFF")
      endif()
      set(optimized "${cpu_dir}/profile_${name}.c")
      add_custom_command(OUTPUT "${optimized}"
        COMMAND "${Python3_EXECUTABLE}" -B "${profile_tool}" "${input}" "${optimized}"
          --profile "${profile_data}" --only ${profile_${name}} --passes ${profile_passes} --strict
        DEPENDS "${input}" "${profile_tool}" "${profile_data}" VERBATIM)
      set(input "${optimized}")
      set(profile_headers "${guest_dir}/profile32.h")
    endif()
    # Keep these functions context-only, even if the original five targets
    # in an overlapping translation unit also use flag and x87 passes.
    if(FOCOM_EXTRA_CONTEXT AND "context" IN_LIST profile_passes AND DEFINED context_${name})
      set(cached "${cpu_dir}/context_${name}.c")
      add_custom_command(OUTPUT "${cached}"
        COMMAND "${Python3_EXECUTABLE}" -B "${profile_tool}" "${input}" "${cached}"
          --profile "${context_data}" --only ${context_${name}} --passes context --strict
        DEPENDS "${input}" "${profile_tool}" "${context_data}" VERBATIM)
      set(input "${cached}")
      set(profile_headers "${guest_dir}/profile32.h")
    endif()
    if(profile_headers)
      set(profile_flags "/FI${profile_headers}")
    endif()
    set(obj "${cpu_dir}/${name}.obj")
    add_custom_command(OUTPUT "${obj}"
      COMMAND "${FOCOM_CLANG_CL}" /nologo /c /O2 /MD /std:c11 /bigobj /DNDEBUG
        /clang:-ffp-contract=off /clang:-fno-strict-aliasing /clang:-fwrapv
        /clang:-Wno-unused-value /DFOCOM_INDEXED_ICALL=1 ${profile_flags}
        /DRECOMP_RETADDR=0u /DRECOMP_MEM_BASE=0 $<$<BOOL:${FOCOM_TRACE}>:/DRECOMP_TRACE=1>
        "/I${cpu_dir}" "/I${guest_dir}" "/I${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen"
        "/I${CMAKE_CURRENT_SOURCE_DIR}/src/runtime" "/I${toolkit}" "/Fo${obj}" "${input}"
      DEPENDS "${input}" ${profile_headers} "${cpu_dir}/recomp_types.h" "${guest_dir}/cpu_calls.h"
        "${guest_dir}/cpu_entry.h" "${guest_dir}/cpu_stack.h" "${guest_dir}/indirect.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen/recomp_funcs.h"
      VERBATIM)
    if(name STREQUAL "hot_0053")
      add_custom_command(OUTPUT "${obj}" APPEND DEPENDS "${guest_dir}/native_geometry.h")
    elseif(name STREQUAL "submit_0052")
      add_custom_command(OUTPUT "${obj}" APPEND DEPENDS "${guest_dir}/submit_material.h")
    endif()
    list(APPEND objects "${obj}")
  endforeach()
  set(GEN_SOURCES ${objects})
endif()

# Compile the getter as a host translation unit, outside the guest objects.
if(FOCOM_HOT_LIFT)
  list(APPEND GEN_SOURCES "${guest_dir}/hot_context.c")
  if(FOCOM_CONTEXT_PROBE)
    set_property(SOURCE "${guest_dir}/hot_context.c" APPEND PROPERTY COMPILE_DEFINITIONS FOCOM_CONTEXT_PROBE)
  endif()
endif()
