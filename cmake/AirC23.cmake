# Options are registered before the WASI/Emscripten branch returns so the
# same knobs exist in every AIR C23 configuration.
option(AIR_EXPERIMENTAL_C_OUTPUT_INLINE "Build support for bounded private output-helper inlining" ON)
option(AIR_USE_MIMALLOC "Use bundled mimalloc in hosted AIRcc executables" ON)
option(AIR_C23_DEFAULT_INTEGRATED_AS "Use AIR's integrated assembler by default on x86-64 ELF" ON)

# The C23 compiler is a host tool: with AIR_BUILD_TOOLS=OFF nothing here has
# a target to attach to. The options above stay registered for consistency.
if(NOT AIR_BUILD_TOOLS)
  return()
endif()

option(AIR_C23_ALLOW_NON_X86_HOST
  "Build the C23 host tools on a non-x86-64 Linux host (portable target subset)" OFF)
set(AIR_C23_WASI_HOST OFF)
if(EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "WASI")
  set(AIR_C23_WASI_HOST ON)
elseif(CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
       OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  if(NOT AIR_C23_ALLOW_NON_X86_HOST)
    message(FATAL_ERROR "The C23 AIR compiler currently targets native Linux x86-64 SysV "
      "(set AIR_C23_ALLOW_NON_X86_HOST=ON for the portable target subset)")
  endif()
  message(STATUS "AIR C23 host tools: non-x86-64 host, building the portable target subset")
endif()
if(AIR_BUILD_TESTS)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
endif()
set(AIRC23_SRC "${CMAKE_CURRENT_SOURCE_DIR}/c23/frontend")
set(AIRC23_IAS tools/assemblair/ias.c tools/assemblair/ias_elf.c
  tools/assemblair/ias_x64.c tools/assemblair/x64_encode.c
  tools/assemblair/assemblair.c tools/assemblair/effects.c tools/assemblair/contract.c
  tools/assemblair/target_aarch64.c tools/assemblair/target_rv64.c
  tools/assemblair/ias_cfi.c tools/assemblair/ias_dwarf.c)
set(AIRC23_FE_CORE
  "${AIRC23_SRC}/common.c"
  "${AIRC23_SRC}/attributes.c" "${AIRC23_SRC}/lex.c" "${AIRC23_SRC}/pp.c" "${AIRC23_SRC}/types.c"
  "${AIRC23_SRC}/expr.c" "${AIRC23_SRC}/parser.c"
  "${AIRC23_SRC}/cir.c" "${AIRC23_SRC}/cir_data.c" "${AIRC23_SRC}/cir_sanitize.c"
  "${AIRC23_SRC}/reflect.c"
  "${AIRC23_SRC}/static_image.c" "${AIRC23_SRC}/emit_cir.c"
  "${AIRC23_SRC}/cir_x87.c" "${AIRC23_SRC}/cir_air.c" "${AIRC23_SRC}/wasm_module.c" "${AIRC23_SRC}/asm_air.c" "${AIRC23_SRC}/asm_registers.c"
  "${AIRC23_SRC}/cir_llvm_symbols.c" "${AIRC23_SRC}/cir_llvm_globals.c"
  ${AIRC23_IAS})
if(AIR_C23_WASI_HOST)
  add_library(airc23_wasi_core OBJECT ${AIRC23_FE_CORE})
  target_compile_features(airc23_wasi_core PRIVATE c_std_11)
  target_link_libraries(airc23_wasi_core PRIVATE AIR::headers)
  target_compile_definitions(airc23_wasi_core PRIVATE AIR_C23_TARGET_X86_64_LINUX_ELF=1)
  if(EMSCRIPTEN)
    target_sources(airc23_wasi_core PRIVATE c23/wasi_fs_shim.c)
    target_compile_options(air PRIVATE
      "-sSUPPORT_LONGJMP=wasm"
      "-sWASM_LEGACY_EXCEPTIONS=0")
    target_compile_options(airc23_wasi_core PRIVATE
      "-sSUPPORT_LONGJMP=wasm"
      "-sWASM_LEGACY_EXCEPTIONS=0")
  endif()
  add_executable(airc23-fe "${AIRC23_SRC}/main.c" $<TARGET_OBJECTS:airc23_wasi_core>)
  target_compile_features(airc23-fe PRIVATE c_std_11)
  target_compile_definitions(airc23-fe PRIVATE AIR_C23_TARGET_X86_64_LINUX_ELF=1)
  target_link_libraries(airc23-fe PRIVATE AIR::air m)
  add_executable(aircc c23/native_driver.c "${AIRC23_SRC}/main.c" $<TARGET_OBJECTS:airc23_wasi_core>)
  target_compile_features(aircc PRIVATE c_std_11)
  target_compile_definitions(aircc PRIVATE
    AIR_C23_WASI_HOST=1
    AIR_C23_TARGET_X86_64_LINUX_ELF=1
    AIRC23_FE_EMBEDDED_MAIN=1)
  target_link_libraries(aircc PRIVATE AIR::air m)
  if(EMSCRIPTEN)
    foreach(wasi_target IN ITEMS airc23-fe aircc)
      set_target_properties(${wasi_target} PROPERTIES SUFFIX ".wasm")
      target_compile_options(${wasi_target} PRIVATE
        "-sSUPPORT_LONGJMP=wasm"
        "-sWASM_LEGACY_EXCEPTIONS=0")
      target_link_options(${wasi_target} PRIVATE
        "-sSTANDALONE_WASM=1"
        "-sSUPPORT_LONGJMP=wasm"
        "-sWASM_LEGACY_EXCEPTIONS=0"
        "-sALLOW_MEMORY_GROWTH=0"
        "-sINITIAL_MEMORY=67108864"
        "-sSTACK_SIZE=4194304")
    endforeach()
  endif()
  return()
endif()
# Common core is compiled once and linked into the standalone frontend,
# in-process driver and source formatter. AIRC23_FE_EMBEDDED_MAIN controls
# only the frontend entry point, not the shared lexer/parser/code generator.
add_library(airc23_native_core OBJECT ${AIRC23_FE_CORE})
if(AIR_EXPERIMENTAL_C_OUTPUT_INLINE)
  set_property(SOURCE "${AIRC23_SRC}/cir_air.c" APPEND PROPERTY COMPILE_DEFINITIONS
    AIR_EXPERIMENTAL_C_OUTPUT_INLINE=1)
else()
  set_property(SOURCE "${AIRC23_SRC}/cir_air.c" APPEND PROPERTY COMPILE_DEFINITIONS
    AIR_EXPERIMENTAL_C_OUTPUT_INLINE=0)
endif()
target_compile_features(airc23_native_core PRIVATE c_std_11)
target_link_libraries(airc23_native_core PRIVATE AIR::air)
add_executable(airc23-fe "${AIRC23_SRC}/main.c" $<TARGET_OBJECTS:airc23_native_core>)
target_compile_features(airc23-fe PRIVATE c_std_11)
target_link_libraries(airc23-fe PRIVATE AIR::air m)
add_executable(airfmt tools/airfmt/main.c $<TARGET_OBJECTS:airc23_native_core>)
target_compile_features(airfmt PRIVATE c_std_11)
target_link_libraries(airfmt PRIVATE AIR::air m)
file(RELATIVE_PATH AIRCC_RELDATA "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBEXECDIR}/air-c23")
target_compile_definitions(airfmt PRIVATE "AIRFMT_LIBEXEC_REL=\"${AIRCC_RELDATA}\"")
add_library(airc23_fe_embedded OBJECT "${AIRC23_SRC}/main.c")
target_compile_features(airc23_fe_embedded PRIVATE c_std_11)
target_compile_definitions(airc23_fe_embedded PRIVATE AIRC23_FE_EMBEDDED_MAIN=1)
target_link_libraries(airc23_fe_embedded PRIVATE AIR::headers)
add_executable(aircc c23/native_driver.c
  c23/e2k_pack.c $<TARGET_OBJECTS:airc23_fe_embedded> $<TARGET_OBJECTS:airc23_native_core>)
target_compile_features(aircc PRIVATE c_std_11)
target_compile_definitions(aircc PRIVATE AIRCC_INPROC_FE=1)
target_link_libraries(aircc PRIVATE AIR::air m)
# Allocator replacement is a hosted executable choice, not a requirement for
# libair embedders or for code produced by aircc. The WASI route returned above.
if(AIR_USE_MIMALLOC)
  find_package(Threads REQUIRED)
  set(AIR_MIMALLOC_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/mimalloc")
  add_library(aircc_host_allocator OBJECT "${AIR_MIMALLOC_SOURCE}/src/static.c")
  target_include_directories(aircc_host_allocator PRIVATE "${AIR_MIMALLOC_SOURCE}/include")
  target_compile_features(aircc_host_allocator PRIVATE c_std_11)
  target_compile_definitions(aircc_host_allocator PRIVATE
    MI_STATIC_LIB MI_MALLOC_OVERRIDE=1 MI_DEBUG=0)
  set_target_properties(aircc_host_allocator PROPERTIES POSITION_INDEPENDENT_CODE ON)
  foreach(host_tool IN ITEMS aircc airc23-fe airfmt)
    target_sources(${host_tool} PRIVATE $<TARGET_OBJECTS:aircc_host_allocator>)
    target_link_libraries(${host_tool} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  endforeach()
  install(FILES "${AIR_MIMALLOC_SOURCE}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/air" RENAME "mimalloc-LICENSE")
  message(STATUS "Hosted AIRcc allocator: bundled mimalloc")
else()
  message(STATUS "Hosted AIRcc allocator: system libc")
endif()
if(AIR_ENABLE_E2K_BACKEND)
  # The C23 E2K ELF packer reuses AIR's VLIW encoder for the entry trampoline.
  target_compile_definitions(aircc PRIVATE AIR_ENABLE_E2K_BACKEND=1)
endif()
if(AIR_C23_DEFAULT_INTEGRATED_AS)
  target_compile_definitions(aircc PRIVATE AIR_C23_DEFAULT_INTEGRATED_AS=1)
else()
  target_compile_definitions(aircc PRIVATE AIR_C23_DEFAULT_INTEGRATED_AS=0)
endif()
target_compile_definitions(aircc PRIVATE "AIRCC_LIBEXEC_REL=\"${AIRCC_RELDATA}\"")
add_custom_target(aircc_headers
  COMMAND "${CMAKE_COMMAND}" -E copy_directory "${AIRC23_SRC}/include" "${CMAKE_CURRENT_BINARY_DIR}/air-c23-include")
add_dependencies(airfmt aircc_headers)
# Use the same numeric core as AIR while keeping private runtime symbols
# separate from the public bit-level API. Link the archive lazily as compiler
# support for generated native objects, including PIC/shared library links.
add_library(aircc_posit STATIC src/posit.c src/posit_math.c)
set_target_properties(aircc_posit PROPERTIES
  OUTPUT_NAME "aircc-posit" POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_link_libraries(aircc_posit PRIVATE AIR::headers)
set(AIRCC_POSIT_SUPPORT_OPS
  from_i64 from_u64 from_f64 from_ld to_i64 to_u64 to_f64 to_ld truth string
  from_posit32 from_posit64
  fabs sqrt trunc floor ceil round fma pow fmod)
foreach(width 32 64)
  foreach(op add sub mul div ${AIRCC_POSIT_SUPPORT_OPS})
    target_compile_definitions(aircc_posit PRIVATE
      "air_posit${width}_${op}=__aircc_posit${width}_${op}_v1")
  endforeach()
endforeach()
target_compile_definitions(aircc_posit PRIVATE
  "air_posit64_to_f32=__aircc_posit64_to_f32_v1")
# Target code, not a hosted libair dependency. Distinct standard-symbol
# archive members permit independently supplied memcpy/memmove/etc.
# The implementation is SSE2 x86-64 code, so it is built only on x86-64 hosts;
# the compiler itself uses the host libc elsewhere.
add_library(aircc_sanitize STATIC c23/sanitize_runtime.c c23/asan_runtime.c)
set_target_properties(aircc_sanitize PROPERTIES OUTPUT_NAME "aircc-sanitize" POSITION_INDEPENDENT_CODE ON)
if(AIR_SANITIZE)
  target_compile_options(aircc_sanitize PRIVATE -fno-sanitize=all)
endif()
add_dependencies(aircc aircc_sanitize)
add_library(aircc_pgo STATIC c23/pgo_runtime.c src/pgo.c)
set_target_properties(aircc_pgo PROPERTIES OUTPUT_NAME "aircc-pgo" POSITION_INDEPENDENT_CODE ON)
target_include_directories(aircc_pgo PRIVATE include)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  add_library(aircc_memory STATIC
    $<TARGET_OBJECTS:air_mem_common_obj>
    runtime/mem/freestanding/memcpy.c runtime/mem/freestanding/abi_memmove.c
    runtime/mem/freestanding/memset.c runtime/mem/freestanding/memcmp.c
    runtime/mem/freestanding/strlen.c runtime/mem/freestanding/memchr.c
    runtime/mem/freestanding/strcmp.c runtime/mem/freestanding/strncmp.c)
  set_target_properties(aircc_memory PROPERTIES OUTPUT_NAME "aircc-memory" POSITION_INDEPENDENT_CODE ON)
  target_compile_options(aircc_memory PRIVATE -O2 -march=x86-64 -mno-avx -msse2 -ffreestanding
    -fno-builtin -fno-stack-protector -fno-lto
    $<$<C_COMPILER_ID:GNU>:-fno-tree-loop-distribute-patterns>)
  # No standard libc spellings in this archive. Host libc remains in charge
  # of ordinary calls; explicit bulk builtins can request private symbols.
  add_library(aircc_native_memory STATIC
    $<TARGET_OBJECTS:air_mem_common_obj>
    $<TARGET_OBJECTS:air_mem_dispatch_obj>
    runtime/mem/native_abi.c src/cpu.c)
  set_target_properties(aircc_native_memory PROPERTIES OUTPUT_NAME "aircc-native-memory" POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(aircc_native_memory PRIVATE AIR::headers)
  target_compile_options(aircc_native_memory PRIVATE -O2 -march=x86-64 -mno-avx -msse2 -ffreestanding
    -fno-builtin -fno-stack-protector -fno-lto
    $<$<C_COMPILER_ID:GNU>:-fno-tree-loop-distribute-patterns>)
  add_dependencies(aircc airc23-fe aircc_headers aircc_posit aircc_memory aircc_native_memory aircc_pgo)
else()
  message(STATUS "aircc-memory: skipped (SSE2 x86-64 implementation); host libc is used")
  add_dependencies(aircc airc23-fe aircc_headers aircc_posit aircc_pgo)
endif()
if(AIR_BUILD_TESTS)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    find_program(AIR_SANITIZER_GCC gcc)
    if(AIR_SANITIZER_GCC)
      add_test(NAME air_c23_native_sanitizers COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_sanitizers.py" "$<TARGET_FILE:aircc>" "${AIR_SANITIZER_GCC}")
      set_tests_properties(air_c23_native_sanitizers PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
    endif()
  endif()
  add_test(NAME airfmt_roundtrip COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/airfmt.py"
    "$<TARGET_FILE:airfmt>" "$<TARGET_FILE:airc23-fe>" "${CMAKE_C_COMPILER}")
  set_tests_properties(airfmt_roundtrip PROPERTIES TIMEOUT 90)
  add_test(NAME air_c23_native_pgo COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_pgo.py"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_native_pgo PROPERTIES TIMEOUT 90)
  add_test(NAME air_c23_native_sroa_inline_combines COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_sroa_inline_combines.py"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_native_sroa_inline_combines PROPERTIES TIMEOUT 90)
  add_test(NAME air_c23_native_simd_inline COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_simd_inline.py"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  add_test(NAME air_c23_native_sroa_copy_out COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_sroa_copy_out.py"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_native_sroa_copy_out PROPERTIES TIMEOUT 90)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    add_test(NAME air_c23_unified_ra_large COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/unified_ra_large.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_unified_ra_large PROPERTIES TIMEOUT 90)
  endif()
  add_test(NAME air_c23_private_scalar_snapshot COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private_scalar_snapshot.py"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  add_test(NAME air_c23_native_sroa_snapshot COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_sroa_snapshot.py"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_native_sroa_snapshot PROPERTIES TIMEOUT 90)
  add_test(NAME air_c23_host_allocator COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/host_allocator.py"
    "$<TARGET_FILE:aircc>" "$<TARGET_FILE:airc23-fe>" "$<BOOL:${AIR_USE_MIMALLOC}>")
  set_tests_properties(air_c23_host_allocator PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  if(Python3_Interpreter_FOUND)
    # OOM (RLIMIT_AS) in the frontend must diagnose, not abort/core.
    add_test(NAME air_c23_oom_no_abort COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/oom_no_abort.py" "$<TARGET_FILE:airc23-fe>")
    set_tests_properties(air_c23_oom_no_abort PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    # A failed emission (RLIMIT_FSIZE) must remove its truncated artifact.
    add_test(NAME air_c23_output_cleanup COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/output_cleanup.py" "$<TARGET_FILE:airc23-fe>")
    set_tests_properties(air_c23_output_cleanup PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
  endif()
  add_test(NAME air_c23_private_copy_rule COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private-copy/check.py"
    --aircc "$<TARGET_FILE:aircc>" --frontend "$<TARGET_FILE:airc23-fe>" --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_private_copy_rule PROPERTIES TIMEOUT 90)
  add_test(NAME air_c23_loop_idioms COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/loop-idioms/check.py"
    --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_loop_idioms PROPERTIES TIMEOUT 120)
  add_test(NAME air_c23_terminal_return_rule COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/terminal-return/check.py"
    --aircc "$<TARGET_FILE:aircc>" --frontend "$<TARGET_FILE:airc23-fe>" --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_c23_terminal_return_rule PROPERTIES TIMEOUT 90)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    add_test(NAME air_c23_source_heat_hints COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/source_heat_hints.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_source_heat_hints PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME air_c23_source_bucket_layout_matrix COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/source_bucket_layout_matrix.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_source_bucket_layout_matrix PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_posit_source_types COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/posit-types/check.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_posit_source_types PROPERTIES TIMEOUT 90)
    add_test(NAME air_c23_posit_arithmetic COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/posit-types/check_arithmetic.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    # Single-threaded (PROCESSORS stays at its default of 1) but expensive:
    # measured ~23 s standalone and ~36 s during a full `ctest -j16` on a
    # loaded host. Allow ~24x the standalone cost so parallel load reports a
    # real failure instead of a timeout.
    set_tests_properties(air_c23_posit_arithmetic PROPERTIES TIMEOUT 600)
    add_test(NAME air_c23_posit_numeric COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/posit-types/check_numeric.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_posit_numeric PROPERTIES TIMEOUT 120)
    add_test(NAME air_c23_abi_preset_matrix COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/abi_preset_matrix.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_abi_preset_matrix PROPERTIES TIMEOUT 180)
    add_test(NAME air_c23_int128 COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/int128/check.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_int128 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
  endif()
  add_executable(air_assemblair_effects tools/assemblair/check_effects.c
    tools/assemblair/effects.c tools/assemblair/assemblair.c tools/assemblair/x64_encode.c)
  target_compile_features(air_assemblair_effects PRIVATE c_std_11)
  add_test(NAME air_assemblair_effects COMMAND "$<TARGET_FILE:air_assemblair_effects>")
  add_executable(air_assemblair_contract tools/assemblair/check_contract.c
    tools/assemblair/contract.c tools/assemblair/effects.c tools/assemblair/assemblair.c tools/assemblair/x64_encode.c)
  target_compile_features(air_assemblair_contract PRIVATE c_std_11)
  add_test(NAME air_assemblair_contract COMMAND "$<TARGET_FILE:air_assemblair_contract>")
  include(tools/assemblair/AssemblairSources.cmake)
  add_executable(air_assemblair_inline_cfg tests/test_air_assemblair_inline_cfg.c
    ${ASSEMBLAIR_INLINE_SOURCES} tools/assemblair/contract.c)
  target_compile_features(air_assemblair_inline_cfg PRIVATE c_std_11)
  target_include_directories(air_assemblair_inline_cfg PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  add_test(NAME air_assemblair_inline_cfg COMMAND air_assemblair_inline_cfg)
  add_executable(air_assemblair_probe tools/assemblair/probe.c tools/assemblair/assemblair.c
    tools/assemblair/x64_encode.c)
  target_compile_features(air_assemblair_probe PRIVATE c_std_11)
  add_test(NAME air_assemblair_typed_slice COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/check.py" "$<TARGET_FILE:air_assemblair_probe>"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  set_tests_properties(air_assemblair_typed_slice PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME air_assemblair_typed_memory COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/check_memory.py" "$<TARGET_FILE:air_assemblair_probe>"
    "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
  # ~12 s CPU but 26-55 s wall on a loaded shared host; 90 s timed out in a
  # full parallel run. Keep a wide margin like the Posit tests.
  set_tests_properties(air_assemblair_typed_memory PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
  add_executable(air_assemblair_cli tools/assemblair/main.c
    tools/assemblair/elf_emit.c tools/assemblair/contract.c
    ${ASSEMBLAIR_INLINE_SOURCES}
    tools/assemblair/ias.c tools/assemblair/ias_elf.c
    tools/assemblair/ias_x64.c tools/assemblair/ias_cfi.c
    tools/assemblair/ias_dwarf.c)
  target_compile_features(air_assemblair_cli PRIVATE c_std_11)
  target_include_directories(air_assemblair_cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  add_test(NAME air_assemblair_unified_parity COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/tests/unified_parity.py"
    --aircc "$<TARGET_FILE:aircc>"
    --assemblair "$<TARGET_FILE:air_assemblair_cli>"
    --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_assemblair_unified_parity PROPERTIES TIMEOUT 180)
  add_test(NAME air_c23_ias COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ias/check.py" "$<TARGET_FILE:aircc>" --extended)
  find_program(AIR_C23_IAS_AS as)
  if(AIR_C23_IAS_AS)
    if(AIR_C23_DEFAULT_INTEGRATED_AS)
      if(NOT CMAKE_CROSSCOMPILING AND CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        add_test(NAME air_c23_ias_object_stream COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ias/object_stream.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
        set_tests_properties(air_c23_ias_object_stream PROPERTIES TIMEOUT 120)
      endif()
      add_test(NAME air_c23_ias_native_default COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ias/native_default.py" "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_ias_native_default PROPERTIES TIMEOUT 300)
    endif()
    add_test(NAME air_c23_ias_parser COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_parser.py")
    add_test(NAME air_c23_ias_x64 COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64.py")
    add_test(NAME air_c23_ias_risc_targets COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ias/risc_targets.py")
    set_tests_properties(air_c23_ias_risc_targets PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    if(NOT CMAKE_CROSSCOMPILING AND CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
      find_program(AIR_C23_IAS_OBJCOPY objcopy)
      if(AIR_C23_IAS_OBJCOPY)
        add_test(NAME air_c23_ias_fma3 COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_fma3.py"
          --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}"
          --as "${AIR_C23_IAS_AS}" --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_fma3 PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_generated_vectors COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_generated_vectors.py"
          --aircc "$<TARGET_FILE:aircc>" --as "${AIR_C23_IAS_AS}"
          --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_generated_vectors PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_evex_writemask COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_evex_writemask.py"
          --aircc "$<TARGET_FILE:aircc>" --as "${AIR_C23_IAS_AS}"
          --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_evex_writemask PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_evex_broadcast COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_evex_broadcast.py"
          --aircc "$<TARGET_FILE:aircc>" --as "${AIR_C23_IAS_AS}"
          --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_evex_broadcast PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_evex_vl COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_evex_vl.py"
          --aircc "$<TARGET_FILE:aircc>" --as "${AIR_C23_IAS_AS}"
          --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_evex_vl PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_evex_transfers COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_evex_transfers.py"
          --aircc "$<TARGET_FILE:aircc>" --as "${AIR_C23_IAS_AS}"
          --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_evex_transfers PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_evex_scalar COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_evex_scalar.py"
          --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}"
          --as "${AIR_C23_IAS_AS}" --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_evex_scalar PROPERTIES TIMEOUT 90)
        add_test(NAME air_c23_ias_scalar_moves COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_x64_scalar_moves.py"
          --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}"
          --as "${AIR_C23_IAS_AS}" --objcopy "${AIR_C23_IAS_OBJCOPY}")
        set_tests_properties(air_c23_ias_scalar_moves PROPERTIES TIMEOUT 90)
      endif()
    endif()
    find_program(AIR_C23_IAS_ADDR2LINE addr2line)
    if(AIR_C23_IAS_ADDR2LINE)
      add_test(NAME air_c23_ias_dwarf COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/test_dwarf.py")
    endif()
  endif()
  find_program(AIR_C23_IAS_GCC gcc)
  find_program(AIR_C23_IAS_CLANG clang)
  find_program(AIR_C23_IAS_READELF readelf)
  find_program(AIR_C23_IAS_LLD ld.lld)
  if(AIR_C23_IAS_GCC AND AIR_C23_IAS_CLANG AND AIR_C23_IAS_LLD)
    add_test(NAME air_c23_ias_plugin_interop COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ias/plugin-interop.sh"
      "$<TARGET_FILE:aircc>" "${AIR_C23_IAS_GCC}" "${AIR_C23_IAS_CLANG}")
  endif()
  find_program(AIR_C23_IAS_LD ld)
  if(AIR_C23_IAS_AS AND AIR_C23_IAS_READELF)
    add_test(NAME air_c23_ias_cfi COMMAND ${CMAKE_COMMAND} -E env
      "CC=${CMAKE_C_COMPILER}"
      sh "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/tests/cfi_interop.sh")
  endif()
  add_test(NAME air_c23_ias_x64_text_parity COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/tests/x64_text_parity.py"
    --cc "${CMAKE_C_COMPILER}" --source-root "${CMAKE_CURRENT_SOURCE_DIR}")
  set_tests_properties(air_c23_ias_x64_text_parity PROPERTIES TIMEOUT 300)
  if(AIR_C23_IAS_GCC AND AIR_C23_IAS_CLANG AND AIR_C23_IAS_READELF AND AIR_C23_IAS_LD)
    add_test(NAME air_c23_ias_elf_interop COMMAND ${CMAKE_COMMAND} -E env
      "CC=${CMAKE_C_COMPILER}" "GCC=${AIR_C23_IAS_GCC}" "CLANG=${AIR_C23_IAS_CLANG}"
      sh "${CMAKE_CURRENT_SOURCE_DIR}/tools/assemblair/tests/elf_interop.sh")
  endif()
endif()
install(TARGETS aircc airfmt RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(TARGETS airc23-fe RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23")
install(TARGETS aircc_sanitize ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23")
install(TARGETS aircc_posit ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23")
if(TARGET aircc_memory)
  install(TARGETS aircc_memory aircc_native_memory ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23" COMPONENT aircc-freestanding-memory)
endif()
install(DIRECTORY "${AIRC23_SRC}/include" DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23")
