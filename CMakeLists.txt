cmake_minimum_required(VERSION 3.16)
project(air VERSION 0.1.0 LANGUAGES C)
enable_language(ASM)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(AIR_TOP_LEVEL OFF)
set(AIR_TESTS_DEFAULT OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(AIR_TOP_LEVEL ON)
  include(CTest)
  set(AIR_TESTS_DEFAULT ${BUILD_TESTING})
endif()
option(AIR_BUILD_TOOLS "Build AIR host tools" ${AIR_TOP_LEVEL})
option(AIR_ENABLE_REFLECTION "Build the optional reflection registry and SDK" OFF)
option(AIR_BUILD_C23 "Build the experimental AIR C23 compiler" OFF)
option(AIR_BUILD_TESTS "Build AIR tests" ${AIR_TESTS_DEFAULT})
option(AIR_TEST_SHARED_CIR_TRACE "Enable and require shared scalar lowering traces in CTest" OFF)
option(AIR_DEBUG_VERIFY "Re-run the AIR verifier after internal transforms even in release builds" OFF)
if(AIR_TOP_LEVEL AND AIR_TEST_SHARED_CIR_TRACE AND NOT (AIR_BUILD_C23 AND AIR_BUILD_TESTS AND AIR_BUILD_TOOLS))
  message(FATAL_ERROR "AIR_TEST_SHARED_CIR_TRACE needs AIR_BUILD_C23, AIR_BUILD_TESTS and AIR_BUILD_TOOLS")
endif()
option(AIR_ENABLE_E2K_BACKEND "Build the experimental e2k code emitter" OFF)
set(AIR_SANITIZE "" CACHE STRING
    "Developer sanitizer build (thread, address, undefined); empty keeps the normal build")
if(AIR_SANITIZE)
  add_compile_options(-fsanitize=${AIR_SANITIZE} -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${AIR_SANITIZE})
endif()

add_library(air_headers INTERFACE)
set_target_properties(air_headers PROPERTIES EXPORT_NAME headers)
target_include_directories(air_headers INTERFACE
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_compile_features(air_headers INTERFACE c_std_11)
add_library(AIR::headers ALIAS air_headers)

# Freestanding memory primitives: musl scalar baseline, musl x86-64 asm and
# our AVX2 path behind one air_cpu_features() dispatcher.
add_library(air_freestanding_mem STATIC
  runtime/mem/dispatcher.c
  runtime/mem/scalar/memcpy.c
  runtime/mem/scalar/memmove.c
  runtime/mem/scalar/memset.c
  runtime/mem/scalar/memcmp.c
  runtime/mem/scalar/strlen.c
  runtime/mem/scalar/strcmp.c
  runtime/mem/scalar/strncmp.c
  runtime/mem/scalar/memchr.c
  runtime/mem/scalar/cosmo/memmove.c
  runtime/mem/_sse2/memcpy.s
  runtime/mem/_sse2/memset.s
  runtime/mem/_sse2/available.c
  runtime/mem/_sse2/scan.c
  runtime/mem/_avx2/mem.c
  runtime/mem/_avx2/scan.c)
target_link_libraries(air_freestanding_mem PUBLIC AIR::headers)
set_property(SOURCE
  runtime/mem/scalar/memcpy.c runtime/mem/scalar/memmove.c
  runtime/mem/scalar/memset.c runtime/mem/scalar/memcmp.c
  runtime/mem/scalar/strlen.c runtime/mem/scalar/strcmp.c
  runtime/mem/scalar/strncmp.c runtime/mem/scalar/memchr.c
  PROPERTY COMPILE_DEFINITIONS
  "memcpy=air_scalar_memcpy;memmove=air_scalar_memmove;memset=air_scalar_memset;memcmp=air_scalar_memcmp;strlen=air_scalar_strlen;strcmp=air_scalar_strcmp;strncmp=air_scalar_strncmp")
add_library(AIR::mem ALIAS air_freestanding_mem)

# Double math/conversions: portable baseline plus SSE2/AVX2 forms.
add_library(air_freestanding_math STATIC
  runtime/math/dispatcher.c
  runtime/math/scalar/math.c
  runtime/math/_sse2/math.c
  runtime/math/_avx2/math.c)
target_link_libraries(air_freestanding_math PUBLIC AIR::headers)
if(UNIX)
  target_link_libraries(air_freestanding_math PUBLIC m)
endif()

# Crypto: portable AES/SHA-256/CRC32C plus x86 hardware paths.
add_library(air_freestanding_crypto STATIC
  runtime/crypto/dispatcher.c
  runtime/crypto/scalar/crypto.c
  runtime/crypto/_x86/crypto.c)
target_link_libraries(air_freestanding_crypto PUBLIC AIR::headers)

# Bit primitives: portable baseline plus x86 POPCNT/LZCNT/TZCNT/BSR.
add_library(air_freestanding_bit STATIC
  runtime/bit/dispatcher.c
  runtime/bit/scalar/bit.c
  runtime/bit/_x86/bit.c)
target_link_libraries(air_freestanding_bit PUBLIC AIR::headers)

include(cmake/AirRewriteRules.cmake)
air_add_optimizer_rule_adapter("${CMAKE_CURRENT_SOURCE_DIR}")
# Installed headers use the checked bootstrap snapshots instead.
target_link_libraries(air_headers INTERFACE "$<BUILD_INTERFACE:air_optimizer_rule_adapter>")

# Optional build-time `ptxas` SASS `.cubin` ahead-of-time assembly for zero-JIT
# `cuModuleLoadData` on Ampere sm_86+ (gracefully skipped when ptxas is absent).
if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|aarch64|arm64)$")
  find_program(AIR_PTXAS_BIN ptxas PATHS /opt/cuda/bin /usr/local/cuda/bin)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(AIR_PTXAS_BIN AND Python3_Interpreter_FOUND)
    set(_air_sass_dir   "${CMAKE_CURRENT_BINARY_DIR}/generated_sass/air")
    set(_air_sass_cubin "${_air_sass_dir}/cuda_coproc_sass.cubin")
    set(_air_sass_out   "${_air_sass_dir}/cuda_coproc_sass.inc")
    add_custom_command(
      OUTPUT "${_air_sass_out}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_air_sass_dir}"
      COMMAND "${AIR_PTXAS_BIN}"
              --gpu-name sm_86
              --opt-level 3
              --register-usage-level 10
              --allow-expensive-optimizations true
              --fmad true
              --device-stack-protector false
              --warn-on-spills
              --warn-on-local-memory-usage
              "${CMAKE_CURRENT_SOURCE_DIR}/include/air/cuda_coproc.ptx"
              -o "${_air_sass_cubin}"
      COMMAND "${Python3_EXECUTABLE}" -c
              "import sys; d=open(sys.argv[1],'rb').read(); q=chr(34); bs=chr(92); lines=[q+''.join(f'{bs}{b:03o}' for b in d[i:i+64])+q for i in range(0,len(d),64)] or [q+q]; open(sys.argv[2],'w').write(chr(10).join(lines)+chr(10))"
              "${_air_sass_cubin}" "${_air_sass_out}"
      DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/include/air/cuda_coproc.ptx"
      COMMENT "Compiling air/cuda_coproc.ptx -> native sm_86 SASS cubin (ptxas -O3 --register-usage-level=10)"
      VERBATIM)
    add_custom_target(air_cuda_coproc_sass DEPENDS "${_air_sass_out}")
    add_library(air_cuda_sass_adapter INTERFACE)
    add_dependencies(air_cuda_sass_adapter air_cuda_coproc_sass)
    target_include_directories(air_cuda_sass_adapter INTERFACE
      "${CMAKE_CURRENT_BINARY_DIR}/generated_sass")
    target_compile_definitions(air_cuda_sass_adapter INTERFACE
      AIR_CUDA_HAS_SASS_CUBIN=1)
    target_link_libraries(air_headers INTERFACE
      "$<BUILD_INTERFACE:air_cuda_sass_adapter>")
  endif()
endif()

# The extracted standalone tree has no Aiwnios HCRT runtime adapters.
# Production libair remains static. A separate PIC copy is only built when
# ordinary native test executables share it; no PIC/PLT change to host tools.
set(AIR_CORE_SOURCES src/abi_profile.c src/air.c src/slp.c src/cpu.c src/bc_vm.c src/cir.c src/bytecode.c src/bytecode_bundle.c src/bytecode_run.c src/interpret.c src/interpret_bundle.c src/posit.c src/posit_math.c src/pgo.c src/sched.c src/tier.c src/x64_sysv.c src/x64_win64.c src/x64_opcode_rows.c src/risc.c src/s390x.c src/text.c src/wasm.c src/llvm_emit.c src/function_layout.c)
# Independently selectable and disabled until native/corpus validation.
# Only this backend's shared optimizer is affected, not RISC or cheap JIT.
option(AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST "x64 AOT: prove direct repeated tests over backward-layout edges" OFF)
if(AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST)
  set_property(SOURCE src/x64_sysv.c APPEND PROPERTY COMPILE_DEFINITIONS AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST=1)
endif()
if(AIR_ENABLE_REFLECTION)
  list(APPEND AIR_CORE_SOURCES src/reflect.c)
  target_include_directories(air_headers INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/reflection/include>")
  target_compile_definitions(air_headers INTERFACE AIR_ENABLE_REFLECTION=1)
  install(FILES reflection/include/air/reflect.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/air")
endif()
if(AIR_ENABLE_E2K_BACKEND)
  include(cmake/E2kBackend.cmake)
endif()
# bc_vm.c's multi-threaded VM uses C11 threads or pthreads.
find_package(Threads QUIET)
function(air_add_core_library target linkage)
  add_library(${target} ${linkage} ${AIR_CORE_SOURCES})
  if(AIR_DEBUG_VERIFY)
    target_compile_definitions(${target} PRIVATE AIR_DEBUG_VERIFY=1)
  endif()
  if(AIR_ENABLE_E2K_BACKEND)
    air_attach_e2k_backend(${target})
  endif()
  target_link_libraries(${target} PUBLIC AIR::headers)
  if(UNIX)
    target_link_libraries(${target} PUBLIC m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(${target} PUBLIC Threads::Threads)
  endif()
endfunction()
air_add_core_library(air STATIC)
add_library(AIR::air ALIAS air)

if(AIR_BUILD_TOOLS)
  add_executable(airc tools/airc.c)
  target_link_libraries(airc PRIVATE AIR::air)
  # bc_vm.c's posit kernels use sqrt/sqrtf; libm is separate on ELF targets.
  if(NOT WIN32)
    target_link_libraries(airc PRIVATE m)
  endif()
  install(TARGETS airc RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  if(AIR_TOP_LEVEL AND NOT CMAKE_SYSTEM_NAME MATCHES "^(Emscripten|WASI)$")
    add_subdirectory(tools/airdb)
    install(TARGETS airdb RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  endif()
endif()

if(AIR_BUILD_C23)
  include(cmake/AirC23.cmake)
endif()

set(AIR_CMAKE_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/AIR")
configure_package_config_file(cmake/AIRConfig.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/AIRConfig.cmake" INSTALL_DESTINATION "${AIR_CMAKE_DIR}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/AIRConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}" COMPATIBILITY ExactVersion)
install(TARGETS air air_headers EXPORT AIRTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(DIRECTORY include/air DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/air")
install(EXPORT AIRTargets NAMESPACE AIR:: DESTINATION "${AIR_CMAKE_DIR}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/AIRConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/AIRConfigVersion.cmake" DESTINATION "${AIR_CMAKE_DIR}")

if(AIR_BUILD_TESTS)
  # ELF native tests can share one build-tree-only DSO. Keep the static
  # archive for production, package consumers, allocator --wrap tests, and
  # performance benchmarks. Cross builds and other OSes retain static tests.
  set(AIR_TEST_SHARED_DEFAULT OFF)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING
     AND NOT AIR_ENABLE_E2K_BACKEND)
    set(AIR_TEST_SHARED_DEFAULT ON)
  endif()
  option(AIR_TEST_SHARED_LIBAIR "Use a build-tree shared library for ordinary AIR tests" ${AIR_TEST_SHARED_DEFAULT})
  set(AIR_TEST_LIBRARY AIR::air)
  if(AIR_TEST_SHARED_LIBAIR)
    air_add_core_library(air_test_shared SHARED)
    set(AIR_TEST_LIBRARY air_test_shared)
  endif()
  enable_testing()
  include(cmake/AirSharedCirTests.cmake)
  air_add_shared_cir_unit_test("${CMAKE_CURRENT_SOURCE_DIR}")
  # Bounded robustness fuzz of the AIRRules generator against malformed
  # .airrule sources; it must always end in a clean diagnostic.
  find_package(Python3 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME air_rule_source_fuzz
      COMMAND "${Python3_EXECUTABLE}" -B
              "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_optimizer_rule_fuzz.py"
              --iterations 3000 --seed 1221)
    set_tests_properties(air_rule_source_fuzz PROPERTIES LABELS "fuzz" TIMEOUT 300)
    # The checked-in RV64 storage table must match its generator and pinned inputs.
    add_test(NAME air_generated_rv64_storage_opcodes
      COMMAND "${Python3_EXECUTABLE}" -B
              "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_rv64_opcodes.py" --check)
  endif()
  if(AIR_BUILD_C23 AND AIR_BUILD_TOOLS)
    if(Python3_Interpreter_FOUND)
      add_test(NAME air_c23_literal_pool COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/literal-pool/check.py" "$<TARGET_FILE:airc23-fe>")
    endif()
    add_test(NAME air_c23_cross_ssa COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/cross_ssa.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_retain_values COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/retain_values.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_retain_values PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_cross_alloc COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/cross_alloc.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_ra_residency COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/residency.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_ra_residency PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_x64ra_gates COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64ra_gates.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_x64ra_gates PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_narrow_ssa_licm COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/narrow_ssa_licm.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_narrow_ssa_licm PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_pass_state_provenance COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pass_state_provenance.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_pass_state_provenance PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_callee_effects_runtime COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/callee_effects.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_callee_effects_runtime PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_cross_simd COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/cross_simd.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_cross_sums COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/cross_sums.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_cross_ssa air_c23_cross_alloc air_c23_cross_simd air_c23_cross_sums PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_volatile COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_volatile.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_native_volatile PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_tier_policy COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/tier_policy.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_tier_policy PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_fn_layout_policy COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/fn_layout_policy.py" "$<TARGET_FILE:aircc>" "gcc")
    set_tests_properties(air_c23_fn_layout_policy PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_global_regalloc COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/global_regalloc_policy.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_global_regalloc PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_global_arg_remat COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_global_arg_remat.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_global_arg_remat PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_x64_spill_recovery COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_spill_recovery.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_x64_spill_recovery PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_scalar_fp_mem COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_scalar_fp_mem.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_scalar_fp_mem PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_driver_flags COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/driver_flags.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_driver_flags PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_var_home_reuse COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/var_home_reuse.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_var_home_reuse PROPERTIES SKIP_RETURN_CODE "77")
    add_test(NAME air_c23_loop_memory COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/loop_memory.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_loop_memory PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_inline_constant_dispatch COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/inline_constant_dispatch.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_inline_constant_dispatch PROPERTIES SKIP_RETURN_CODE 77)
    if(AIR_EXPERIMENTAL_C_OUTPUT_INLINE AND NOT AIR_C23_WASI_HOST)
      add_test(NAME air_c23_output_inline COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/output_inline.py"
        "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    endif()
    add_test(NAME air_c23_private_specialize COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private_specialize.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_private_specialize PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_private_specialize_prune_refresh COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private_specialize_prune_refresh.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_private_specialize_prune_refresh PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_x64_ipra COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_ipra.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_x64_ipra PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_dominated_facts COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/dominated_facts.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_dominated_facts PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_x64_scalar_sinks COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_scalar_sinks.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_x64_scalar_sinks PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_x64_u2f_rounding COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_u2f_rounding.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_x64_u2f_rounding PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_branchless_choice COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/branchless_choice.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_branchless_choice PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_loop_forward COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/loop_forward.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_loop_forward PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_unroll_jam COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/unroll_jam.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_unroll_jam PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_sched_hazard_policy COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/sched_hazard_policy.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_sched_hazard_policy PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_call_affinity COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/call_affinity.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_call_affinity PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_graph_regalloc COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/graph_regalloc_diff.py"
      --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_graph_regalloc PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_graph_leaf_remat COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_graph_leaf_remat.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_graph_leaf_remat PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_aa_restrict COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/aa_restrict.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_aa_restrict PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_loop_iv_sr COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/loop_iv_sr.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_loop_iv_sr PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_loop_unswitch COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/loop_unswitch.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_loop_unswitch PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_vectorize COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_vectorize.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_vectorize PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_minmax COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_minmax.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_minmax PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_svec_kernels COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_svec_kernels.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_svec_kernels PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_promoted_key COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_promoted_key.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_promoted_key PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_sse2_constmul COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_sse2_constmul.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_sse2_constmul PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_iv_reduce COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_iv_reduce.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_iv_reduce PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_vplan_wrap32_sum COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vplan_wrap32_sum.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_vplan_wrap32_sum PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_volatile_record COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_volatile_record.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_native_volatile_record PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_narrow_index COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_narrow_index.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_narrow_index PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_mul_zext32 COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_mul_zext32.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_mul_zext32 PROPERTIES SKIP_RETURN_CODE 77)
    # s390x assembly text + ELF relocations, with a QEMU-validated freestanding
    # run when clang/ld.lld/qemu-s390x are installed.
    add_test(NAME air_c23_s390x_qemu COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/s390x_qemu.py" --aircc "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_s390x_qemu PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_aapcs64_va_cursor COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/aapcs64_va_cursor.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_aapcs64_va_cursor PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_multiarch_native_i32 COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/multiarch_native_i32.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_multiarch_native_i32 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    air_add_shared_cir_c23_test("${CMAKE_CURRENT_SOURCE_DIR}")
    add_executable(air_scalar_reflect_unit tests/scalar_storage/check_reflect.c)
    target_include_directories(air_scalar_reflect_unit PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_features(air_scalar_reflect_unit PRIVATE c_std_11)
    add_test(NAME air_scalar_reflect_query COMMAND air_scalar_reflect_unit)
    if(AIR_ENABLE_REFLECTION)
      add_executable(air_reflect_graph_unit tests/reflection/register_graph.c)
      target_link_libraries(air_reflect_graph_unit PRIVATE air)
      target_compile_features(air_reflect_graph_unit PRIVATE c_std_11)
      add_test(NAME air_reflect_recursive_graph COMMAND air_reflect_graph_unit)
      add_executable(air_reflect_frontend_unit tests/reflection/register_frontend.c c23/frontend/reflect.c)
      target_link_libraries(air_reflect_frontend_unit PRIVATE air)
      target_compile_features(air_reflect_frontend_unit PRIVATE c_std_11)
      add_test(NAME air_c23_reflect_pointee_identity COMMAND air_reflect_frontend_unit)
      add_executable(air_reflect_codec_unit tests/reflection/codec_roundtrip.c)
      target_link_libraries(air_reflect_codec_unit PRIVATE air)
      target_compile_features(air_reflect_codec_unit PRIVATE c_std_11)
      add_test(NAME air_reflect_codec_roundtrip COMMAND air_reflect_codec_unit)
      add_executable(air_reflect_registry_unit tests/reflection/test_registry.c)
      target_link_libraries(air_reflect_registry_unit PRIVATE air)
      target_compile_features(air_reflect_registry_unit PRIVATE c_std_11)
      add_test(NAME air_reflect_registry COMMAND air_reflect_registry_unit)
      # Measurement executable for registry lookup and codec scaling.
      add_executable(bench_air_reflect tests/reflection/bench_reflect_lookup.c)
      target_link_libraries(bench_air_reflect PRIVATE air)
      target_compile_features(bench_air_reflect PRIVATE c_std_11)
    endif()
    if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
       AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      if(AIR_ENABLE_REFLECTION)
        set(_air_reflect_test_mode ON)
      else()
        set(_air_reflect_test_mode OFF)
      endif()
      set(_air_reflect_test_tools "")
      if(TARGET airdb)
        list(APPEND _air_reflect_test_tools --airdb "$<TARGET_FILE:airdb>")
      endif()
      add_test(NAME air_c23_reflection_opt_in COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/reflection/check_opt_in.py"
        --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}"
        --mode "${_air_reflect_test_mode}" ${_air_reflect_test_tools})
      set_tests_properties(air_c23_reflection_opt_in PROPERTIES TIMEOUT 90)
    endif()
    add_test(NAME air_c23_shared_layout COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/reflection/check_layout.py"
      --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_shared_layout PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_native_frontend COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_smoke.py" "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_loop_test COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_loop_test.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_native_byte_copy_loop COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native-byte-copy-loop/check.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_byte_copy_loop PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME air_c23_native_byte_fill_loop COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_byte_fill_loop.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_byte_fill_loop PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME air_c23_native_popcount_loop COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/popcount-loop/check.py"
      --aircc "$<TARGET_FILE:aircc>" --cc "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_popcount_loop PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    # Standalone suites that previously had no CTest entry.
    add_test(NAME air_c23_language_suite COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/language/check.py" --cc "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_language_suite PROPERTIES TIMEOUT 300)
    add_test(NAME air_c23_pedantic COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pedantic_test.py" --cc "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_pedantic PROPERTIES TIMEOUT 120)
    add_test(NAME air_c23_abi_matrix COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/abi/run.py" --candidate "$<TARGET_FILE:aircc>"
      --ref "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_abi_matrix PROPERTIES TIMEOUT 300)
    add_test(NAME air_c23_direct_abi COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/check.py" --cc "$<TARGET_FILE:aircc>"
      --reference "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_direct_abi PROPERTIES TIMEOUT 300)
    add_test(NAME air_c23_native_airrules_targets COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native-airrules-targets.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_native_airrules_targets PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    add_test(NAME air_c23_native_repeated_join COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_repeated_join.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_native_repeated_join PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_constant_aggregate_bytes COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/constant_aggregate_bytes.py"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_decl_constraints COMMAND "${CMAKE_COMMAND}" -E env
      "AIR_C23_FRONTEND=${CMAKE_CURRENT_BINARY_DIR}/aircc" "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/c23_decl_type_test.py")
    add_test(NAME air_c23_native_scope_bindings COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scope_bindings.py" "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_vla COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/language/check_vla.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_gnu_alias_appertain COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-alias-appertain/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_driver COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/c23/native_driver_test.py" "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      add_test(NAME air_c23_native_capture COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_capture.py" "$<TARGET_FILE:aircc>")
    endif()
    add_test(NAME air_c23_march_native COMMAND "${CMAKE_CURRENT_BINARY_DIR}/aircc"
      -march=native -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/march_smoke.c")
    add_test(NAME air_c23_march_unknown COMMAND "${CMAKE_CURRENT_BINARY_DIR}/aircc"
      -march=not-a-cpu -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/march_smoke.c")
    set_tests_properties(air_c23_march_unknown PROPERTIES WILL_FAIL TRUE)
    add_test(NAME air_c23_march_predef COMMAND "${CMAKE_CURRENT_BINARY_DIR}/aircc"
      -march=native -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/march_predef.c")
    add_test(NAME air_c23_march_noavx COMMAND "${CMAKE_CURRENT_BINARY_DIR}/aircc"
      -march=native -mno-avx -DNO_AVX -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/march_predef.c")
    add_test(NAME air_c23_march_cross COMMAND "${CMAKE_CURRENT_BINARY_DIR}/aircc"
      --target=aarch64-linux-gnu -march=native -fsyntax-only "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/march_smoke.c")
    set_tests_properties(air_c23_march_cross PROPERTIES WILL_FAIL TRUE)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/check_aircc_rv64.py")
      add_test(NAME air_c23_cross_rv64 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/check_aircc_rv64.py"
        --aircc "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_cross_rv64 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/check_aircc_aarch64.py")
      add_test(NAME air_c23_cross_aarch64 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/check_aircc_aarch64.py"
        --aircc "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_cross_aarch64 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/va-risc/check.py")
      foreach(va_target aarch64 riscv64)
        add_test(NAME air_c23_va_${va_target} COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/va-risc/check.py"
          --aircc "$<TARGET_FILE:aircc>" --target ${va_target})
        set_tests_properties(air_c23_va_${va_target} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
      endforeach()
    endif()
    add_test(NAME air_c23_target_guard COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/targets/check_targets.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_target_guard PROPERTIES TIMEOUT 120)
    if(TARGET airc AND NOT CMAKE_CROSSCOMPILING AND
       CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      add_test(NAME air_c23_airbc COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/targets/check_airbc.py"
        "$<TARGET_FILE:aircc>" "$<TARGET_FILE:airc>" "$<TARGET_FILE:airc23-fe>")
      set_tests_properties(air_c23_airbc PROPERTIES TIMEOUT 120)
    endif()
    add_test(NAME air_c23_wasm_emit COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wasm/check_wasm.py" "$<TARGET_FILE:aircc>"
      "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_wasm_emit PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_wasm_object COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wasm/check_object.py" "$<TARGET_FILE:aircc>"
      "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_wasm_object PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_wasm_symbol_immediates COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wasm/check_symbol_immediates.py" "$<TARGET_FILE:aircc>"
      "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_wasm_symbol_immediates PROPERTIES TIMEOUT 180)
    add_test(NAME air_c23_llvm_vararg_definitions COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_vararg_definitions.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_vararg_definitions PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_vararg_calls COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_vararg_calls.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_vararg_calls PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_aggregate_va COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_aggregate_va.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_aggregate_va PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_emit_llvm COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_emit_llvm.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_native_emit_llvm PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_via_air COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_via_air.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_via_air PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_module COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_module.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_module PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
    add_test(NAME air_c23_llvm_air_copy COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_copy.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_copy PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_large_copy COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_large_copy.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_large_copy PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_f80 COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_f80.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_f80 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_i128 COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_i128.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_i128 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    add_test(NAME air_c23_llvm_large_switch COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_large_switch.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_large_switch PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    add_test(NAME air_c23_llvm_scalar_calls COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_scalar_calls.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_scalar_calls PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_va_definitions COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_va_definitions.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_va_definitions PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_aggregate_transport COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_aggregate_transport.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_aggregate_transport PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_returns_twice COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_returns_twice.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_returns_twice PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
    add_test(NAME air_c23_llvm_inline_attrs COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_inline_attrs.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_inline_attrs PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
    add_test(NAME air_c23_llvm_air_large_cfg COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_large_cfg.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_large_cfg PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_air_labels COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_labels.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_labels PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_general_aggregate_transport COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_general_aggregate_transport.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_general_aggregate_transport PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
    add_test(NAME air_c23_llvm_air_mixed_abi COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_air_mixed_abi.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_air_mixed_abi PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    add_test(NAME air_c23_llvm_nested_aggregate_transport COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_nested_aggregate_transport.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_nested_aggregate_transport PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
    add_test(NAME air_c23_llvm_empty_reg_guard COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_empty_reg_guard.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_empty_reg_guard PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_function_visibility COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_function_visibility.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_function_visibility PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME air_c23_llvm_multilink COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_multilink.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_multilink PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
    add_test(NAME air_c23_llvm_int128 COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_int128.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_int128 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
    add_test(NAME air_c23_ias_llvm_bypass COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ias/llvm_bypass.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_ias_llvm_bypass PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME air_c23_llvm_local_alignment COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_local_alignment.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_local_alignment PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_global_alignment COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_global_alignment.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_global_alignment PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_sysv_ir COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_sysv_ir.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}" clang)
    set_tests_properties(air_c23_llvm_sysv_ir PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_sysv_fp COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_sysv_fp.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_sysv_fp PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_llvm_globals COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_globals_review.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_globals PROPERTIES SKIP_RETURN_CODE 77)
    foreach(vendor_lto IN ITEMS gcc full thin)
      add_test(NAME air_c23_foreign_lto_${vendor_lto} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_foreign_lto.py" "$<TARGET_FILE:aircc>" "${vendor_lto}")
      set_tests_properties(air_c23_foreign_lto_${vendor_lto} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
    # Native AIR LTO transport/optimizer tests no longer describe an active
    # compiler mode. LLVM/foreign-link tests remain independently registered.
    add_test(NAME air_c23_native_schedule_modes COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_schedule_modes.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_frame_slp COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frame_slp.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_canonical_scalar_load COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/canonical_scalar_load.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_nsw_addr_fold COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/nsw_addr_fold.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_product_factor COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/product-factor/check.sh"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_lto_policy COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/lto_policy.py"
      "$<TARGET_FILE:aircc>" "$<TARGET_FILE:airc23-fe>")
    add_test(NAME air_c23_native_asm_side_sections COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/asm_side_sections.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_asm_weak_movabs COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-weak-movabs/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnuc_compat COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/gnuc_compat.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_int128_typedefs COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/int128_typedefs.py"
      "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_native_wide COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wide_native.py"
      --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --host-cc "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_wide_float COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wide_float_native.py"
      --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --host-cc "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_static_const_init COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/static-const-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_array_append COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/array_append.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_binary128 COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/binary128-native/check.sh"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_binary128 PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_gnu_hosted_builtins COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-hosted-builtins/check.sh"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_gnu_hosted_builtins PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_gnu_startup COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-startup.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_long_double64 COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/long-double64-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_wide_x87 COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wide_x87_native.py"
      --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --host-cc "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_atomic COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/atomic-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_n_atomic COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-n-atomic/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_atomic_extra COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-atomic-extra/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_atomic_fetch COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-atomic-fetch/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_atomic_generic COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-atomic-generic/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_sync COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-sync-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_atomic_wide COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-atomic-wide/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_icall_pinned COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/icall-pinned-native/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_transparent_union COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/transparent-union-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_sse2_bitwise COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_sse2_bitwise.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_sse2_bitwise PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_native_sse2_movntdq COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_sse2_movntdq.py"
      "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    set_tests_properties(air_c23_native_sse2_movntdq PROPERTIES SKIP_RETURN_CODE 77)
    if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
       AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      add_test(NAME air_c23_native_sysv_overaligned COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/sysv-overaligned/check.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
      add_test(NAME air_c23_native_ymm_residue COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64-ymm-residue/check.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
      if(Python3_Interpreter_FOUND)
        add_test(NAME air_c23_x86_clang_compatibility_spellings COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_intrinsic_clang_aliases.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc")
        set_tests_properties(air_c23_x86_clang_compatibility_spellings PROPERTIES TIMEOUT 120)
        foreach(x86_check IN ITEMS public_intrinsic_controls intrinsic_call_clobbers)
          add_test(NAME air_c23_x86_${x86_check} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_${x86_check}.py"
            "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
          set_tests_properties(air_c23_x86_${x86_check} PROPERTIES TIMEOUT 120)
        endforeach()
        add_test(NAME air_c23_x86_scoped_intrinsics COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_scoped_intrinsics.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
        add_test(NAME air_c23_vector_object_abi COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_vector_object_abi.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
        set_tests_properties(air_c23_vector_object_abi PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        add_test(NAME air_c23_zmm_object_abi COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_zmm_object_abi.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
        set_tests_properties(air_c23_zmm_object_abi PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
        add_test(NAME air_c23_ms_vector_abi COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_ms_vector_abi.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
        set_tests_properties(air_c23_ms_vector_abi PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
        add_test(NAME air_c23_x86_guarded_memory COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_intrinsic_memory.py"
          --air "${CMAKE_CURRENT_BINARY_DIR}/aircc" --ref "${CMAKE_C_COMPILER}")
        set_tests_properties(air_c23_x86_guarded_memory PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        add_test(NAME air_c23_x86_control_forms COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_intrinsic_controls.py"
          --air "${CMAKE_CURRENT_BINARY_DIR}/aircc" --ref "${CMAKE_C_COMPILER}"
          --filter "^_mm(256_clmulepi64_epi128|_cmp_sd|512_mask_ternarylogic_epi32)$")
        set_tests_properties(air_c23_x86_control_forms PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        add_test(NAME air_c23_avx512_forms COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_intrinsic_form_oracle.py"
          --air "${CMAKE_CURRENT_BINARY_DIR}/aircc" --ref "${CMAKE_C_COMPILER}"
          --filter "^_mm512_(mask_abs_pd|abs_pd|mask_add_epi32|maskz_and_epi32|fpclass|maskz_sqrt_pd)$")
        set_tests_properties(air_c23_avx512_forms PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

      endif()
    endif()
    add_test(NAME air_c23_native_gnu_v4sf_sysv COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-v4sf-sysv/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_complex_float COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/complex-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_complex_real COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/complex-native/real.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}" "${Python3_EXECUTABLE}")
    if(TARGET aircc_memory) # Native Linux x86-64 executable tests, never WASI-hosted.
      add_test(NAME air_c23_freestanding_memory_runtime COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/freestanding-memory/runtime-check.py"
        "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}" "$<TARGET_FILE:aircc_memory>")
      add_test(NAME air_c23_fixed_memory_freestanding COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/fixed_memory_builtins.py"
        "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    endif()
    add_test(NAME air_c23_native_memory_builtins COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/memory-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_memchr_builtin COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/memchr-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_string_builtins COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/string-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_clear_cache COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/clear-cache-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_object_size COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/object-size-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_gnu_empty_stride COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-empty-stride/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_alignof COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-alignof/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_offsetof COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-offsetof/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnu_disabled_block_alignment COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-disabled-align/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_gnu_no_stack_clash COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-stack-clash-default/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_s390x_direct_call COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/s390x-direct-call/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    set_tests_properties(air_c23_s390x_direct_call PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_s390x_odd_literal COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/s390x-odd-literal/run.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    set_tests_properties(air_c23_s390x_odd_literal PROPERTIES SKIP_RETURN_CODE 77)
    find_program(AIR_C23_GCC_REFERENCE gcc)
    if(AIR_C23_GCC_REFERENCE)
      # Direct-mode smoke tests that predate this test list and were not
      # wired into CMake, Bazel or CI anywhere. Each passed when run by hand.
      add_test(NAME air_c23_native_direct_builtin_va COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/builtin_va.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_direct_code_model COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/code_model.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_native_direct_elf_linkage COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/elf_linkage.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_direct_general_registers COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/general_registers.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_native_direct_kernel_flags COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/kernel_flags.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_native_direct_reachability COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/reachability.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_native_gnu_inline_u128 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu_inline_u128.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_bmi COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_bmi.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_wmm COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_wmm.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_carry COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_carry.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_flags COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_flags.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_unused_const COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/unused_const.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_signbit_zero COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/signbit_zero_combine.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_avx2_shuffle COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_avx2_shuffle.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_native_x64_avx2_shuffle PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_native_x64_rotate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_rotate.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_counter COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_counter.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_crc32 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_crc32.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_isfinite COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/isfinite.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_bsr COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_bsr.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_common_mask_union COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/common_mask_union.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_arithmetic_liveness COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/arithmetic_liveness.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_all_bits_unary COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/all_bits_unary.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_pause COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_pause.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_expect_probability COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/expect_probability.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_packed_enum COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-packed-enum/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_extern_void COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-extern-void/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_section_flags COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-section-flags/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_aggregate_cast COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-aggregate-cast/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_prefetch COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-prefetch/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_kernel_stack8 COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/kernel-stack8/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_dwarf COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/dwarf.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      foreach(_air_tco_arch aarch64 riscv64)
        add_test(NAME air_c23_${_air_tco_arch}_sibling COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/risc_sibling.py"
          "$<TARGET_FILE:aircc>" "${_air_tco_arch}")
        set_tests_properties(air_c23_${_air_tco_arch}_sibling PROPERTIES SKIP_RETURN_CODE 77)
      endforeach()
      add_test(NAME air_c23_native_ternary_sibling COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/ternary_sibling.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_tail_word_forward COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/tail_word_forward.py" $<TARGET_FILE:aircc>)
      set_tests_properties(air_c23_native_tail_word_forward PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_native_tail_framed_locals COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/tail_framed_locals.py" $<TARGET_FILE:aircc>)
      set_tests_properties(air_c23_native_tail_framed_locals PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_native_tail_handler_locals COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/tail_handler_locals.py" $<TARGET_FILE:aircc>)
      set_tests_properties(air_c23_native_tail_handler_locals PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_native_preserve_none COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/preserve_none.py" $<TARGET_FILE:aircc>)
      set_tests_properties(air_c23_native_preserve_none PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_native_musttail_vector COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/musttail_vector.py" $<TARGET_FILE:aircc>)
      set_tests_properties(air_c23_native_musttail_vector PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_native_musttail COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/musttail.py" $<TARGET_FILE:aircc>)
      add_test(NAME air_c23_native_sibling_calls COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/sibling_calls.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_native_self_tail_loop COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/self_tail_loop.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_frame_offset COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frame-offset/check.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_risc_frame_offset COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frame-offset/risc.py" "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_risc_frame_offset PROPERTIES TIMEOUT 180)
      add_test(NAME air_c23_native_gnu_ms_abi COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-ms-abi/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_ms_abi_entries COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_ms_abi_entries.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_ms_abi_entries PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_x64_default_abi COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_default_abi.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_default_abi PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_x64_gnu_nonlocal COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_gnu_nonlocal.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_gnu_nonlocal PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_atomic_void_pointer COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/atomic_void_pointer.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_skip_rax COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-skip-rax/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_no_store_data_races COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-store-data-races/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_auto_zero COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-auto-zero/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_strict_flex COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-strict-flex/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_frame_asm_memory COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frame-asm-memory/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_dead_cfg COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/dead-cfg/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_unused_globals COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/unused-globals/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}"
        "$<TARGET_FILE:airc23-fe>")
      add_test(NAME air_c23_native_gnu_enum_range COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-enum-range/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_typedef_align COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-typedef-align/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_vdso_alt_unwind COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/vdso-alt-unwind/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_inline_linkage COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-inline-linkage/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_bitint_padding COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-bitint-padding/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_bitint_asm COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-bitint-asm/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_bitint_atomic COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-bitint-atomic/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_m16_assembler COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-m16-assembler/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_ctz COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_ctz.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_private_pic COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_private_pic.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_named_segments COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_named_segments.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_named_segments PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_x64_tls_atomic_exchange COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_tls_atomic_exchange.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_tls_atomic_exchange PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_x64_early_leaf COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_early_leaf.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_early_leaf PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_c23_private_dispatch_byte COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private_dispatch_byte.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_private_dispatch_byte PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
      if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
         AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        add_test(NAME air_c23_x64_avx2_typed_int COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_avx2_typed_int.py"
          "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
        set_tests_properties(air_c23_x64_avx2_typed_int PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
        add_test(NAME air_c23_x64_narrow_eq_memory COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_narrow_eq_memory.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
        add_test(NAME air_c23_guard_branch_fusion COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/guard_branch_fusion.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
        add_test(NAME air_c23_abi_transfer COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/abi_transfer.py"
          "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
        set_tests_properties(air_c23_abi_transfer PROPERTIES TIMEOUT 180)
        add_test(NAME air_c23_compact_wide_divmod COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wide_divmod.py"
          "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
        set_tests_properties(air_c23_compact_wide_divmod PROPERTIES TIMEOUT 240)
        add_test(NAME air_c23_x64_rmw_immediate COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_rmw_immediate.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
        add_test(NAME air_c23_x64_mem_cmp_fold COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_mem_cmp_fold.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
        add_test(NAME air_c23_stage_determinism COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/stage_determinism.py"
          "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/include")
      endif()
      add_test(NAME air_c23_x64_add_immediate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_add_immediate.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_zext32 COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_zext32.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_store_immediate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_store_immediate.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_dead_call_result COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_dead_call_result.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_bitfield_zero_mask COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/bitfield_zero_mask.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_global_rsp COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/global-rsp/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_overflow COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/overflow_native.py"
        --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --gcc "${AIR_C23_GCC_REFERENCE}" --random 16)
      add_test(NAME air_c23_native_inline COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_inline.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_home_index COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/home_index.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_branchy_inline COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/branchy_inline.py"
        "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_lowbits_operands COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/lowbits_operands.py"
        "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_rotate_idioms COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/rotate_idioms.py"
        "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_native_callback_residency COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_callback_residency.py"
        "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_distinct_unreachable COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/distinct_unreachable.py"
        "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_vplan_pair COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_vplan_pair.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_callbacks COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_callbacks.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
      add_test(NAME air_c23_native_gnu_inline_immediate COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-inline-immediate/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_asm_goto_immediate COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-asm-goto-immediate/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_asm_callee_pins COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-asm-callee-pins/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_asm_liveness COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-asm-live/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_checked_contract COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-checked-contract/check.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_asm_cross_edge COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-asm-cross-edge/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_bool_abi COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/bool-abi/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_compound_string COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/compound-string/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_range_initializer COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-range-initializer/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_gnu_case_ranges COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-case-ranges/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_constexpr_values COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/constexpr-values/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_goto COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-goto/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_legacy_high COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-legacy-high/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_xmm_clobber COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-xmm-clobber/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_scalar_xmm COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-scalar-xmm/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_memory_cc COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-memory-cc/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_z_modifier COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-z-modifier/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_amp_output COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-amp-output/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_asm_immediate_matrix COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-immediate-matrix/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_tls COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/tls/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_aggregate COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native-aggregate/test.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
    endif()
    add_executable(air_c23_asm_register_effects_test
      tests/c23/frontend/asm_register_effects.c c23/frontend/asm_registers.c)
    target_include_directories(air_c23_asm_register_effects_test PRIVATE c23/frontend)
    add_test(NAME air_c23_asm_register_effects COMMAND air_c23_asm_register_effects_test)
    if(AIR_C23_GCC_REFERENCE)
      add_test(NAME air_c23_asm_record_input COMMAND "${CMAKE_COMMAND}" -E env
        "AIR_C23_GCC_REFERENCE=${AIR_C23_GCC_REFERENCE}"
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm_record_input.py"
        "$<TARGET_FILE:aircc>")
    endif()
    add_test(NAME air_c23_native_lexical COMMAND "${CMAKE_COMMAND}" -E env
      "AIR_C23_FRONTEND=$<TARGET_FILE:airc23-fe>"
      "AIRC23_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/c23/frontend/include"
      "${Python3_EXECUTABLE}" -m unittest discover
      -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend" -p "*_test.py")
    add_test(NAME air_c23_native_x87 COMMAND "${CMAKE_COMMAND}" -E env
      "CANDIDATE=${CMAKE_CURRENT_BINARY_DIR}/aircc" sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x87abi/run.sh")
    set_tests_properties(air_c23_native_x87 PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME air_c23_frame_mem2reg COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frame_mem2reg.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_frame_volatile_private COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frame_volatile_private.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_x64_label_calls COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/test_x64_label_calls.py" --cc "$<TARGET_FILE:aircc>")
    if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
       AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      add_test(NAME air_c23_x64_icache_entry COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_icache_entry.py" "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_x64_label_dispatch COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/test_x64_label_dispatch.py" --cc "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_computed_goto_passes COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/computed_goto_passes.py" "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_giant_eval_frame COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/giant_eval_frame.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_ceval_frame_layout COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ceval_frame_layout.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_canonical_branch_inputs COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/canonical_branch_inputs.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_logical_value_chains COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/logical_value_chains.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_private_record_copy COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private_record_copy.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_bitfield_span_loads COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/bitfield_span_loads.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_short_private_homes COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/short_private_homes.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_record_select_inline COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/record_select_inline.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_large_dispatch_leaves COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/large_dispatch_leaves.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_inline_refcount_helpers COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/inline_refcount_helpers.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_static_loop_inline COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/static_loop_inline.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_tls_rmw_inline COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_tls_rmw_inline.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_gotpcrelx COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_gotpcrelx.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_gotpcrelx PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      add_test(NAME air_c23_driver_complete_diagnostics COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/driver_diagnostic_replay.py" "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_pch_wire_bounds COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pch_wire_bounds.py" "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_pch_wire_bounds PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      add_test(NAME air_c23_pch_edges COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pch_edges.py" "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_pch_edges PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      add_test(NAME air_c23_pch_prefix COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pch_prefix.py" "$<TARGET_FILE:aircc>")
      set_tests_properties(air_c23_pch_prefix PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      add_test(NAME air_c23_full_visibility_index COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/full_visibility_index.py" "${CMAKE_C_COMPILER}")
      set_tests_properties(air_c23_full_visibility_index PROPERTIES TIMEOUT 120)
      add_test(NAME air_c23_elf_default_visibility COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/elf_default_visibility.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_elf_default_visibility PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      add_test(NAME air_c23_x64_tls_symbol_alias COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_tls_symbol_alias.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_x64_tls_symbol_alias PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      add_test(NAME air_c23_x64_leaf_frame_chain COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_leaf_frame_chain.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_fp_gpr_ra COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_fp_gpr_ra.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_private_debug_homes COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/private_debug_homes.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_ssa_interval_guards COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/ssa_interval_guards.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_scalar_record_snapshots COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scalar_record_snapshots.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_dispatch_record_joins COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/dispatch_record_joins.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_scalar_abi_call COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scalar_abi_call.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_pair_abi_call COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pair_abi_call.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_pair_abi_leaf COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/pair_abi_leaf.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_scalar_abi_leaf COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scalar_abi_leaf.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_debug_scalar_homes COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/debug_scalar_homes.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_dispatch_slots COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/dispatch_slots.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_large_dispatch COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/large_dispatch.py" "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_x64_label_mask COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_label_mask.py" "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_x64_selector_tiers COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_selector_tiers.py" "$<TARGET_FILE:aircc>")
      add_test(NAME air_c23_range_phi_native COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/range_phi_native.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_wave4_ceval_insns COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_wave4_ceval_insns.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
    endif()
    set_tests_properties(air_c23_x64_label_calls PROPERTIES TIMEOUT 60)
    add_test(NAME air_c23_block_provenance COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/block_provenance.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_inner_mem2reg COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/inner_mem2reg.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_dispatch_homes COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/dispatch_homes.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_scoped_mem2reg_default COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scoped_mem2reg_default.py" "$<TARGET_FILE:aircc>")
    if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
       AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND AIR_C23_GCC_REFERENCE)
      add_test(NAME air_c23_direct_entry_locals COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct_entry_locals.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_direct_entry_locals_shared COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct_entry_locals_shared.py" "$<TARGET_FILE:aircc>" --gcc "${AIR_C23_GCC_REFERENCE}")
      set_tests_properties(air_c23_direct_entry_locals_shared PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
      add_test(NAME air_c23_scalar_tbaa COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scalar_tbaa.py" "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
    endif()
    add_test(NAME air_c23_native_preprocessing COMMAND "${CMAKE_COMMAND}" -E env
      "AIRC23_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/c23/frontend/include"
      "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_pp.py"
      --cc "$<TARGET_FILE:airc23-fe>")
    add_test(NAME air_c23_macro_hash_index COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/hash_index.py" --cc "$<TARGET_FILE:airc23-fe>")
    add_test(NAME air_c23_allocation_stage COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/allocation_stage.py" "$<TARGET_FILE:aircc>")
    add_executable(air_c23_scrub_unreachable_ir tests/c23/scrub_unreachable_ir.c)
    target_include_directories(air_c23_scrub_unreachable_ir PRIVATE c23/frontend)
    target_link_libraries(air_c23_scrub_unreachable_ir PRIVATE AIR::headers)
    target_compile_features(air_c23_scrub_unreachable_ir PRIVATE c_std_11)
    add_test(NAME air_c23_scrub_unreachable_ir COMMAND "$<TARGET_FILE:air_c23_scrub_unreachable_ir>")
    add_test(NAME air_c23_macro_shape_scratch COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/macro_shape_scratch.py" "$<TARGET_FILE:aircc>")
    add_executable(air_c23_scoped_scratch tests/c23/frontend/scoped_scratch.c)
    target_include_directories(air_c23_scoped_scratch PRIVATE c23/frontend)
    target_link_libraries(air_c23_scoped_scratch PRIVATE AIR::headers)
    target_compile_features(air_c23_scoped_scratch PRIVATE c_std_11)
    add_test(NAME air_c23_scoped_scratch COMMAND "$<TARGET_FILE:air_c23_scoped_scratch>")
    add_executable(air_c23_sroa_scratch tests/c23/frontend/sroa_scratch.c)
    target_include_directories(air_c23_sroa_scratch PRIVATE c23/frontend)
    target_link_libraries(air_c23_sroa_scratch PRIVATE AIR::headers)
    target_compile_features(air_c23_sroa_scratch PRIVATE c_std_11)
    add_test(NAME air_c23_sroa_scratch COMMAND "$<TARGET_FILE:air_c23_sroa_scratch>")
    add_executable(air_c23_small_string tests/c23/frontend/small_string.c c23/frontend/common.c)
    target_include_directories(air_c23_small_string PRIVATE c23/frontend)
    target_link_libraries(air_c23_small_string PRIVATE AIR::headers)
    target_compile_features(air_c23_small_string PRIVATE c_std_11)
    add_test(NAME air_c23_small_string COMMAND "$<TARGET_FILE:air_c23_small_string>")
    add_executable(air_c23_pp_probe tests/c23/frontend/pp_probe.c
      c23/frontend/common.c c23/frontend/lex.c c23/frontend/pp.c)
    target_include_directories(air_c23_pp_probe PRIVATE c23/frontend)
    target_link_libraries(air_c23_pp_probe PRIVATE AIR::headers)
    target_compile_features(air_c23_pp_probe PRIVATE c_std_11)
    add_test(NAME air_c23_frontend_arena COMMAND "$<TARGET_FILE:air_c23_pp_probe>" --arena-check)
    add_test(NAME air_c23_token_layout COMMAND "$<TARGET_FILE:air_c23_pp_probe>" --token-layout-check)
    add_test(NAME air_c23_pp_conformance COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/pp_conformance.py"
      --probe "$<TARGET_FILE:air_c23_pp_probe>")
    add_test(NAME air_c23_pp_stdc_predef COMMAND "${CMAKE_COMMAND}" -E env
      "AIRC23_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/c23/frontend/include"
      "$<TARGET_FILE:airc23-fe>" -std=c23 -E -o /dev/null
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/pp_stdc_predef.c")
    add_test(NAME air_c23_clang_audit_harness COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/clang/full_test.py")
    add_test(NAME air_c23_provenance_harness COMMAND "${CMAKE_COMMAND}" -E env
      "AIR_TEST_PROVENANCE_CC=$<TARGET_FILE:aircc>" "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/realbuild/clean_project_gate_test.py")
    add_test(NAME air_c23_self_host_plan COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/realbuild/self_host_gate_test.py")
    add_test(NAME air_c23_gcc_harness COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gcc_suite_test.py")
    add_test(NAME air_c23_gcc_dejagnu_selector COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gcc_dejagnu_test.py")
  endif()
  add_executable(air_emit examples/emit.c)
  target_link_libraries(air_emit PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_emit COMMAND air_emit)
  add_executable(test_e2k_alloc tests/test_e2k_alloc.c src/e2k_alloc.c)
  target_link_libraries(test_e2k_alloc PRIVATE AIR::headers)
  add_test(NAME air_e2k_alloc COMMAND test_e2k_alloc)
  add_executable(test_e2k_encode tests/test_e2k_encode.c src/e2k_encode.c)
  target_link_libraries(test_e2k_encode PRIVATE AIR::headers)
  add_test(NAME air_e2k_encode COMMAND test_e2k_encode)
  add_executable(test_e2k_sched tests/test_e2k_sched.c src/e2k_sched.c src/e2k_encode.c)
  target_link_libraries(test_e2k_sched PRIVATE AIR::headers)
  add_test(NAME air_e2k_sched COMMAND test_e2k_sched)
  if(AIR_ENABLE_E2K_BACKEND)
    add_executable(test_e2k_backend tests/test_e2k_backend.c)
    air_apply_e2k_options(test_e2k_backend)
    target_compile_definitions(test_e2k_backend PRIVATE
      AIR_EXPERIMENTAL_E2K_VOLATILE=$<BOOL:${AIR_EXPERIMENTAL_E2K_VOLATILE}>)
    target_link_libraries(test_e2k_backend PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_e2k_backend COMMAND test_e2k_backend)
    if(AIR_EXPERIMENTAL_E2K_SSA)
      add_executable(test_e2k_ssa tests/test_e2k_ssa.c)
      target_link_libraries(test_e2k_ssa PRIVATE ${AIR_TEST_LIBRARY})
      add_test(NAME air_e2k_ssa COMMAND test_e2k_ssa)
    endif()
    if(AIR_EXPERIMENTAL_E2K_UNROLL)
      add_executable(test_e2k_unroll tests/test_e2k_unroll.c)
      target_link_libraries(test_e2k_unroll PRIVATE ${AIR_TEST_LIBRARY})
      add_test(NAME air_e2k_unroll COMMAND test_e2k_unroll)
    endif()
    if(AIR_EXPERIMENTAL_E2K_PACKED)
      add_executable(test_e2k_packed tests/test_e2k_packed.c)
      target_link_libraries(test_e2k_packed PRIVATE ${AIR_TEST_LIBRARY})
      add_test(NAME air_e2k_packed COMMAND test_e2k_packed)
      add_executable(test_e2k_qp_clusters tests/test_e2k_qp_clusters.c)
      target_link_libraries(test_e2k_qp_clusters PRIVATE ${AIR_TEST_LIBRARY})
      add_test(NAME air_e2k_qp_clusters COMMAND test_e2k_qp_clusters)
    endif()
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    add_executable(test_e2k_bridge tests/test_e2k_bridge.c src/e2k_bridge.c)
    target_include_directories(test_e2k_bridge PRIVATE src)
    target_link_libraries(test_e2k_bridge PRIVATE Threads::Threads AIR::headers)
    if(AIR_ENABLE_E2K_BACKEND)
      air_apply_e2k_options(test_e2k_bridge)
    endif()
    target_compile_options(test_e2k_bridge PRIVATE -UNDEBUG)
    add_test(NAME air_e2k_bridge COMMAND test_e2k_bridge)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(e2k|elbrus)" AND AIR_ENABLE_E2K_BACKEND)
      enable_language(ASM)
      add_library(air_e2k_test_gateway STATIC src/e2k_bridge.c src/e2k_gateway.S)
      air_apply_e2k_options(air_e2k_test_gateway)
      target_link_libraries(air_e2k_test_gateway PRIVATE AIR::headers Threads::Threads)
      target_link_libraries(test_e2k_backend PRIVATE air_e2k_test_gateway m)
      if(AIR_EXPERIMENTAL_E2K_SSA)
        target_link_libraries(test_e2k_ssa PRIVATE air_e2k_test_gateway m)
      endif()
      if(AIR_EXPERIMENTAL_E2K_UNROLL)
        target_link_libraries(test_e2k_unroll PRIVATE air_e2k_test_gateway)
      endif()
      if(AIR_EXPERIMENTAL_E2K_PACKED)
        target_link_libraries(test_e2k_packed PRIVATE air_e2k_test_gateway)
        target_link_libraries(test_e2k_qp_clusters PRIVATE air_e2k_test_gateway)
      endif()
      add_executable(test_e2k_thunk tests/test_e2k_thunk.c src/e2k_thunk.c)
      air_apply_e2k_options(test_e2k_thunk)
      target_link_libraries(test_e2k_thunk PRIVATE ${AIR_TEST_LIBRARY} air_e2k_test_gateway m)
      add_test(NAME air_e2k_thunk COMMAND test_e2k_thunk)
      add_executable(test_e2k_arith tests/test_e2k_arith.c)
      air_apply_e2k_options(test_e2k_arith)
      target_link_libraries(test_e2k_arith PRIVATE ${AIR_TEST_LIBRARY} air_e2k_test_gateway m)
      add_test(NAME air_e2k_arith COMMAND test_e2k_arith)
      add_executable(test_e2k_task tests/test_e2k_task.c src/e2k_thunk.c)
      air_apply_e2k_options(test_e2k_task)
      target_link_libraries(test_e2k_task PRIVATE ${AIR_TEST_LIBRARY} air_e2k_test_gateway m)
      add_test(NAME air_e2k_task COMMAND test_e2k_task)
    endif()
  endif()

  add_executable(test_api tests/test_api.c)
  target_link_libraries(test_api PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_api COMMAND test_api)
  add_executable(test_assemblair_headers tests/test_assemblair_headers.c)
  target_link_libraries(test_assemblair_headers PRIVATE AIR::headers)
  add_test(NAME air_assemblair_headers COMMAND test_assemblair_headers)
  add_executable(test_lex_class_span tests/test_lex_class_span.c)
  target_link_libraries(test_lex_class_span PRIVATE AIR::headers)
  add_test(NAME air_lex_class_span COMMAND test_lex_class_span)
  add_executable(test_air_lex tests/test_air_lex.c)
  target_link_libraries(test_air_lex PRIVATE AIR::headers)
  add_test(NAME air_lex COMMAND test_air_lex)
  if(TARGET airc AND UNIX)
    add_test(NAME air_abi_driver_flag
      COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/air_abi_flag.sh"
        "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air"
        "${CMAKE_CURRENT_BINARY_DIR}/air-abi-flag")
  endif()
  add_executable(test_air_native_tail_layout tests/test_air_native_tail_layout.c)
  target_include_directories(test_air_native_tail_layout PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_compile_features(test_air_native_tail_layout PRIVATE c_std_11)
  add_test(NAME air_native_tail_abi_layout COMMAND test_air_native_tail_layout)
  add_executable(test_abi_profile tests/test_abi_profile.c)
  target_link_libraries(test_abi_profile PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_abi_profile COMMAND test_abi_profile)
  add_executable(test_air_llvm_emit tests/test_air_llvm_emit.c)
  target_link_libraries(test_air_llvm_emit PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_llvm_emit COMMAND test_air_llvm_emit)
  add_executable(test_air_llvm_large_switch tests/test_air_llvm_large_switch.c)
  target_link_libraries(test_air_llvm_large_switch PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_llvm_large_switch COMMAND test_air_llvm_large_switch)
  add_executable(test_air_llvm_labels tests/test_air_llvm_labels.c)
  target_link_libraries(test_air_llvm_labels PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_llvm_labels COMMAND test_air_llvm_labels)
  add_executable(test_air_va_semantic tests/test_air_va_semantic.c)
  target_link_libraries(test_air_va_semantic PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_va_semantic COMMAND test_air_va_semantic)
  add_executable(test_air_f80_semantic tests/test_air_f80_semantic.c)
  target_link_libraries(test_air_f80_semantic PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_f80_semantic COMMAND test_air_f80_semantic)
  add_executable(test_air_i128_semantic tests/test_air_i128_semantic.c)
  target_link_libraries(test_air_i128_semantic PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_i128_semantic COMMAND test_air_i128_semantic)
  add_executable(test_air_llvm_inline_policy tests/test_air_llvm_inline_policy.c)
  target_link_libraries(test_air_llvm_inline_policy PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_llvm_inline_policy COMMAND test_air_llvm_inline_policy)
  add_executable(test_text_api tests/test_text_api.c)
  target_link_libraries(test_text_api PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_text_api COMMAND test_text_api)
  add_executable(test_air_valid_results tests/test_air_valid_results.c)
  target_link_libraries(test_air_valid_results PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_valid_results COMMAND test_air_valid_results)
  add_executable(test_x64_tls_symbol_provenance tests/test_x64_tls_symbol_provenance.c)
  target_link_libraries(test_x64_tls_symbol_provenance PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_x64_tls_symbol_provenance COMMAND test_x64_tls_symbol_provenance)
  add_executable(test_air_descriptor_init tests/test_air_descriptor_init.c)
  target_link_libraries(test_air_descriptor_init PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_descriptor_init COMMAND test_air_descriptor_init)
  add_executable(test_full_text tests/test_full_text.c)
  target_link_libraries(test_full_text PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_full_text COMMAND test_full_text)
  add_executable(test_air_volatile tests/test_air_volatile.c)
  target_link_libraries(test_air_volatile PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_volatile COMMAND test_air_volatile)
  add_executable(test_air_virtual_volatile tests/test_air_virtual_volatile.c)
  target_link_libraries(test_air_virtual_volatile PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_virtual_volatile COMMAND test_air_virtual_volatile)
  add_executable(test_air_volatile_text tests/test_air_volatile_text.c)
  target_link_libraries(test_air_volatile_text PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_volatile_text COMMAND test_air_volatile_text)
  add_executable(test_air_wasm_types tests/test_air_wasm_types.c)
  target_link_libraries(test_air_wasm_types PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_wasm_types COMMAND test_air_wasm_types)
  find_program(AIR_WASM_TYPES_NODE NAMES node nodejs)
  if(AIR_WASM_TYPES_NODE AND TARGET airc AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME air_wasm_standard_calls
      COMMAND "${AIR_WASM_TYPES_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_standard_calls.mjs"
        "$<TARGET_FILE:test_air_wasm_types>" "$<TARGET_FILE:airc>")
    set_tests_properties(air_wasm_standard_calls PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  add_executable(test_air_wasm_relocs tests/test_air_wasm_relocs.c)
  target_link_libraries(test_air_wasm_relocs PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_wasm_relocs COMMAND test_air_wasm_relocs)
  if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_executable(test_air_volatile_risc_emit tests/test_air_volatile_risc_emit.c)
      target_link_libraries(test_air_volatile_risc_emit PRIVATE ${AIR_TEST_LIBRARY})
      foreach(target IN ITEMS aarch64 rv64 s390x)
        add_test(NAME air_volatile_${target} COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_air_volatile_risc.py"
          "$<TARGET_FILE:test_air_volatile_risc_emit>" "${target}")
        set_tests_properties(air_volatile_${target} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      endforeach()
      if(TARGET airc)
        foreach(target IN ITEMS x64-sysv aarch64 rv64 s390x)
          add_test(NAME air_volatile_text_${target} COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_air_volatile_text.py" "$<TARGET_FILE:airc>"
            "$<TARGET_FILE:test_air_volatile_text>" "${target}")
          set_tests_properties(air_volatile_text_${target} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        endforeach()
      endif()
    endif()
  endif()
  add_executable(test_air_placement tests/test_air_placement.c)
  target_link_libraries(test_air_placement PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_placement COMMAND test_air_placement)
  add_executable(test_air_unroll tests/test_air_unroll.c)
  target_link_libraries(test_air_unroll PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_unroll COMMAND test_air_unroll)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    add_executable(test_air_guarded_unroll tests/test_air_guarded_unroll.c)
    target_link_libraries(test_air_guarded_unroll PRIVATE ${AIR_TEST_LIBRARY})
    target_compile_definitions(test_air_guarded_unroll PRIVATE AIR_EXPERIMENTAL_BACKWARD_LAYOUT_TEST=1)
    add_test(NAME air_guarded_unroll COMMAND test_air_guarded_unroll)
  endif()
  add_executable(test_c23_callee_effects tests/c23/test_callee_effects.c)
  target_include_directories(test_c23_callee_effects PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME air_c23_callee_effects COMMAND test_c23_callee_effects)
  add_executable(test_air_aa tests/test_air_aa.c)
  target_link_libraries(test_air_aa PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_aa COMMAND test_air_aa)
  add_executable(test_air_remat tests/test_air_remat.c)
  target_link_libraries(test_air_remat PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_remat COMMAND test_air_remat)
  add_executable(test_air_cmov tests/test_air_cmov.c)
  target_link_libraries(test_air_cmov PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cmov COMMAND test_air_cmov)
  add_executable(test_air_local_slots tests/test_air_local_slots.c)
  target_link_libraries(test_air_local_slots PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_local_slots COMMAND test_air_local_slots)
  add_executable(test_air_shared_epilogue tests/test_air_shared_epilogue.c)
  target_link_libraries(test_air_shared_epilogue PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_shared_epilogue COMMAND test_air_shared_epilogue)
  add_executable(test_arm_index tests/test_arm_index.c)
  target_link_libraries(test_arm_index PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_arm_index COMMAND test_arm_index)
  add_executable(test_switch tests/test_switch.c)
  target_link_libraries(test_switch PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_switch COMMAND test_switch)
  if(TARGET airc AND NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
     AND Python3_Interpreter_FOUND)
    add_test(NAME air_aarch64_switch_bit COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_aarch64_switch_bit.py" "$<TARGET_FILE:airc>")
    set_tests_properties(air_aarch64_switch_bit PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()
  add_executable(test_air_dominated_facts tests/test_air_dominated_facts.c)
  target_link_libraries(test_air_dominated_facts PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_dominated_facts COMMAND test_air_dominated_facts)
  add_executable(test_air_loop_forward tests/test_air_loop_forward.c)
  target_link_libraries(test_air_loop_forward PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_loop_forward COMMAND test_air_loop_forward)
  add_executable(test_air_loop tests/test_air_loop.c)
  target_link_libraries(test_air_loop PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_loop COMMAND test_air_loop)
  add_executable(test_air_loop_idiom tests/test_air_loop_idiom.c)
  target_link_libraries(test_air_loop_idiom PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_loop_idiom COMMAND test_air_loop_idiom)
  add_executable(test_air_memchr tests/test_air_memchr.c)
  target_link_libraries(test_air_memchr PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_memchr COMMAND test_air_memchr)
  if(TARGET airc AND NOT CMAKE_CROSSCOMPILING AND Python3_Interpreter_FOUND)
    add_test(NAME air_memchr_targets COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_air_memchr_targets.py" "$<TARGET_FILE:airc>")
    set_tests_properties(air_memchr_targets PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()
  add_executable(test_air_vectorize tests/test_air_vectorize.c)
  target_link_libraries(test_air_vectorize PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_vectorize COMMAND test_air_vectorize)
  add_executable(test_air_slp tests/test_air_slp.c)
  target_link_libraries(test_air_slp PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_slp COMMAND test_air_slp)
  add_executable(test_air_vector_ssa tests/test_air_vector_ssa.c)
  target_link_libraries(test_air_vector_ssa PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_vector_ssa COMMAND test_air_vector_ssa)
  add_executable(test_air_cpu tests/test_air_cpu.c)
  target_link_libraries(test_air_cpu PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cpu COMMAND test_air_cpu)
  add_executable(test_air_vplan_early tests/test_air_vplan_early.c)
  target_link_libraries(test_air_vplan_early PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_vplan_early COMMAND test_air_vplan_early)
  add_executable(test_air_vplan_pair tests/test_air_vplan_pair.c)
  target_link_libraries(test_air_vplan_pair PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_vplan_pair COMMAND test_air_vplan_pair)
  add_executable(test_air_vectorize_counted tests/test_air_vectorize_counted.c)
  target_link_libraries(test_air_vectorize_counted PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_vectorize_counted COMMAND test_air_vectorize_counted)
  add_executable(test_air_vplan_svec tests/test_air_vplan_svec.c)
  target_link_libraries(test_air_vplan_svec PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_vplan_svec COMMAND test_air_vplan_svec)
  add_executable(bench_air_vectorize_counted tests/bench_air_vectorize_counted.c)
  target_link_libraries(bench_air_vectorize_counted PRIVATE AIR::air)
  add_executable(bench_air_jit_vectorize tests/bench_air_jit_vectorize.c)
  target_link_libraries(bench_air_jit_vectorize PRIVATE AIR::air)
  add_executable(bench_air_mem tests/bench_air_mem.c)
  target_link_libraries(bench_air_mem PRIVATE air_freestanding_mem AIR::air)
  add_executable(bench_air_scan tests/bench_air_scan.c)
  target_link_libraries(bench_air_scan PRIVATE air_freestanding_mem AIR::air)
  add_executable(test_air_bit tests/test_air_bit.c)
  target_link_libraries(test_air_bit PRIVATE air_freestanding_bit ${AIR_TEST_LIBRARY})
  add_test(NAME air_bit COMMAND test_air_bit)
  add_executable(test_air_math tests/test_air_math.c)
  target_link_libraries(test_air_math PRIVATE air_freestanding_math ${AIR_TEST_LIBRARY} m)
  add_test(NAME air_math COMMAND test_air_math)
  add_executable(test_air_crypto tests/test_air_crypto.c)
  target_link_libraries(test_air_crypto PRIVATE air_freestanding_crypto ${AIR_TEST_LIBRARY})
  add_test(NAME air_crypto COMMAND test_air_crypto)
  add_executable(test_narrow tests/test_narrow.c)
  target_link_libraries(test_narrow PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_narrow COMMAND test_narrow)
  find_package(Threads QUIET)
  add_executable(test_air_pgo tests/test_air_pgo.c)
  target_link_libraries(test_air_pgo PRIVATE ${AIR_TEST_LIBRARY} $<$<BOOL:${Threads_FOUND}>:Threads::Threads>)
  add_test(NAME air_pgo COMMAND test_air_pgo)
  add_executable(test_air_pgo_session tests/test_air_pgo_session.c)
  target_link_libraries(test_air_pgo_session PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_pgo_session COMMAND test_air_pgo_session)
  add_executable(test_air_integer_rhs_rules tests/test_integer_rhs_rules.c)
  target_link_libraries(test_air_integer_rhs_rules PRIVATE AIR::headers)
  target_compile_definitions(test_air_integer_rhs_rules PRIVATE AIR_RULES_STATS=1)
  add_test(NAME air_integer_rhs_rules COMMAND test_air_integer_rhs_rules)
  # The same oracle over the checked-in snapshot: this is the embedding the
  # Python-free C bootstrap consumes, so it must stay executable, not just
  # textually current.
  add_executable(test_air_integer_rhs_rules_bootstrap tests/test_integer_rhs_rules.c)
  target_link_libraries(test_air_integer_rhs_rules_bootstrap PRIVATE AIR::headers)
  target_compile_definitions(test_air_integer_rhs_rules_bootstrap PRIVATE
    AIR_RULES_STATS=1 AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_integer_rhs_rules_bootstrap COMMAND test_air_integer_rhs_rules_bootstrap)
  add_executable(test_air_integer_identity_rules tests/test_integer_identity_rules.c)
  target_link_libraries(test_air_integer_identity_rules PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_integer_identity_rules COMMAND test_air_integer_identity_rules)
  add_executable(test_air_integer_identity_rules_bootstrap tests/test_integer_identity_rules.c)
  target_link_libraries(test_air_integer_identity_rules_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_integer_identity_rules_bootstrap PRIVATE
    AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_integer_identity_rules_bootstrap COMMAND test_air_integer_identity_rules_bootstrap)
  add_executable(test_air_scalar_rule_fuzz tests/test_scalar_rule_fuzz.c)
  target_link_libraries(test_air_scalar_rule_fuzz PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_scalar_rule_fuzz COMMAND test_air_scalar_rule_fuzz)
  # Bounded robustness fuzz of the untrusted input decoders: AIR text, AIRBC
  # 1.0/1.1/1.2, the profile-4 VM loader and, in reflection builds, .air.reflect.
  add_executable(air_fuzz_input_formats tests/fuzz_input_formats.c)
  target_link_libraries(air_fuzz_input_formats PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_input_format_fuzz
    COMMAND air_fuzz_input_formats --iterations 20000 --seed 1221
            "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air")
  set_tests_properties(air_input_format_fuzz PROPERTIES LABELS "fuzz" TIMEOUT 120)
  add_executable(test_air_rule_differential tests/test_air_rule_differential.c)
  target_link_libraries(test_air_rule_differential PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_rule_differential PRIVATE AIR_RULES_STATS=1)
  add_test(NAME air_rule_differential COMMAND test_air_rule_differential)
  add_executable(test_air_rule_differential_bootstrap tests/test_air_rule_differential.c)
  target_link_libraries(test_air_rule_differential_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_rule_differential_bootstrap PRIVATE
    AIR_FORCE_BOOTSTRAP_RULES=1 AIR_RULES_STATS=1)
  add_test(NAME air_rule_differential_bootstrap COMMAND test_air_rule_differential_bootstrap)
  if(TARGET air_generate_rewrite_rules)
    # The harness is deterministic. Both embeddings must print the same
    # decisions (rule count, case count, firing count and every PASS line).
    add_test(NAME air_rule_embedding_differential
      COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_rule_decisions.py"
        "$<TARGET_FILE:test_air_rule_differential>"
        "$<TARGET_FILE:test_air_rule_differential_bootstrap>")
  endif()
  add_executable(test_air_x64_target_rules tests/test_x64_target_rules.c)
  target_link_libraries(test_air_x64_target_rules PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_x64_target_rules COMMAND test_air_x64_target_rules)
  add_executable(test_air_x64_target_rules_bootstrap tests/test_x64_target_rules.c)
  target_link_libraries(test_air_x64_target_rules_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_x64_target_rules_bootstrap PRIVATE
    AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_x64_target_rules_bootstrap COMMAND test_air_x64_target_rules_bootstrap)
  add_executable(test_air_risc_target_rules tests/test_risc_target_rules.c)
  target_link_libraries(test_air_risc_target_rules PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_risc_target_rules COMMAND test_air_risc_target_rules)
  add_executable(test_air_risc_target_rules_bootstrap tests/test_risc_target_rules.c)
  target_link_libraries(test_air_risc_target_rules_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_risc_target_rules_bootstrap PRIVATE
    AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_risc_target_rules_bootstrap COMMAND test_air_risc_target_rules_bootstrap)
  add_executable(test_air_s390x_target_rules tests/test_s390x_target_rules.c)
  target_link_libraries(test_air_s390x_target_rules PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_s390x_target_rules COMMAND test_air_s390x_target_rules)
  add_executable(test_air_s390x_target_rules_bootstrap tests/test_s390x_target_rules.c)
  target_link_libraries(test_air_s390x_target_rules_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_s390x_target_rules_bootstrap PRIVATE
    AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_s390x_target_rules_bootstrap COMMAND test_air_s390x_target_rules_bootstrap)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_executable(air_target_rule_qemu_gen tests/target_rule_qemu_gen.c)
    target_link_libraries(air_target_rule_qemu_gen PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_target_rules_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_target_qemu.sh
              $<TARGET_FILE:air_target_rule_qemu_gen>
              ${CMAKE_CURRENT_BINARY_DIR}/target-qemu)
    set_tests_properties(air_target_rules_qemu PROPERTIES SKIP_RETURN_CODE 77)
    if(TARGET airc AND Python3_Interpreter_FOUND)
      set(AIR_RISC_FMA_AIRCC_ARG)
      if(TARGET aircc)
        set(AIR_RISC_FMA_AIRCC_ARG $<TARGET_FILE:aircc>)
        add_test(NAME air_x64_fma
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_x64_fma.py
                  $<TARGET_FILE:airc> $<TARGET_FILE:aircc>)
        set_tests_properties(air_x64_fma PROPERTIES SKIP_RETURN_CODE 77
                            ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
        add_test(NAME air_fma_contract
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fma_contract.py
                  $<TARGET_FILE:airc> $<TARGET_FILE:aircc>)
        set_tests_properties(air_fma_contract PROPERTIES SKIP_RETURN_CODE 77
                            ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
        add_test(NAME air_fma_slp
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fma_slp.py
                  $<TARGET_FILE:airc> $<TARGET_FILE:aircc>)
        set_tests_properties(air_fma_slp PROPERTIES SKIP_RETURN_CODE 77
                            ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
        add_test(NAME air_fma_vplan
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fma_vplan.py
                  $<TARGET_FILE:airc> $<TARGET_FILE:aircc>)
        set_tests_properties(air_fma_vplan PROPERTIES SKIP_RETURN_CODE 77
                            ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
      endif()
      add_test(NAME air_risc_fma
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_risc_fma.py
                $<TARGET_FILE:airc> ${AIR_RISC_FMA_AIRCC_ARG})
      set_tests_properties(air_risc_fma PROPERTIES SKIP_RETURN_CODE 77)
    endif()
  endif()
  add_executable(test_air_cfg_optin tests/test_air_cfg_optin.c)
  target_link_libraries(test_air_cfg_optin PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_optin COMMAND test_air_cfg_optin)
  add_executable(test_air_cfg_optin_bootstrap tests/test_air_cfg_optin.c)
  target_link_libraries(test_air_cfg_optin_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_optin_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_optin_bootstrap COMMAND test_air_cfg_optin_bootstrap)
  add_executable(test_air_cfg_thread tests/test_air_cfg_thread.c)
  target_link_libraries(test_air_cfg_thread PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_thread COMMAND test_air_cfg_thread)
  add_executable(test_air_isa_ext tests/test_air_isa_ext.c)
  target_link_libraries(test_air_isa_ext PRIVATE ${AIR_TEST_LIBRARY} m)
  add_test(NAME air_isa_ext COMMAND test_air_isa_ext)
  add_executable(test_air_block_renumber tests/test_air_block_renumber.c)
  target_link_libraries(test_air_block_renumber PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_block_renumber COMMAND test_air_block_renumber)
  add_executable(test_air_block_store tests/test_air_block_store.c)
  target_link_libraries(test_air_block_store PRIVATE ${AIR_TEST_LIBRARY})
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_air_block_store PRIVATE -Wall -Wextra -Werror=unused-function)
  endif()
  add_test(NAME air_block_store COMMAND test_air_block_store)
  add_executable(test_air_jnz_explicit tests/test_air_jnz_explicit.c)
  target_link_libraries(test_air_jnz_explicit PRIVATE ${AIR_TEST_LIBRARY})
  if(TARGET airc23-fe)
    add_test(NAME air_jnz_explicit COMMAND test_air_jnz_explicit $<TARGET_FILE:airc23-fe>)
  else()
    add_test(NAME air_jnz_explicit COMMAND test_air_jnz_explicit)
  endif()
  if(UNIX AND NOT APPLE)
    # Allocation-failure sweep: every Wasm failure exit must release its IR.
    add_executable(test_wasm_oom_cleanup tests/test_wasm_oom_cleanup.c)
    target_link_libraries(test_wasm_oom_cleanup PRIVATE AIR::air)
    target_link_options(test_wasm_oom_cleanup PRIVATE
      "-Wl,--wrap=malloc" "-Wl,--wrap=calloc" "-Wl,--wrap=realloc" "-Wl,--wrap=free")
    add_test(NAME air_wasm_oom_cleanup COMMAND test_wasm_oom_cleanup)
  endif()
  add_executable(test_air_cfg_effects tests/test_air_cfg_effects.c)
  target_link_libraries(test_air_cfg_effects PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_effects COMMAND test_air_cfg_effects)
  add_executable(test_air_cfg_effects_bootstrap tests/test_air_cfg_effects.c)
  target_link_libraries(test_air_cfg_effects_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_effects_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_effects_bootstrap COMMAND test_air_cfg_effects_bootstrap)
  add_executable(test_air_cfg_repeated_join tests/test_air_cfg_repeated_join.c)
  target_link_libraries(test_air_cfg_repeated_join PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_repeated_join COMMAND test_air_cfg_repeated_join)
  add_executable(test_air_cfg_repeated_join_bootstrap tests/test_air_cfg_repeated_join.c)
  target_link_libraries(test_air_cfg_repeated_join_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_repeated_join_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_repeated_join_bootstrap COMMAND test_air_cfg_repeated_join_bootstrap)
  add_executable(test_air_cfg_deep_oracle tests/test_air_cfg_deep_oracle.c)
  target_link_libraries(test_air_cfg_deep_oracle PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_deep_oracle COMMAND test_air_cfg_deep_oracle)
  add_executable(test_air_cfg_deep_oracle_bootstrap tests/test_air_cfg_deep_oracle.c)
  target_link_libraries(test_air_cfg_deep_oracle_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_deep_oracle_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_deep_oracle_bootstrap COMMAND test_air_cfg_deep_oracle_bootstrap)
  add_executable(test_air_cfg_transfer tests/test_air_cfg_transfer.c)
  target_link_libraries(test_air_cfg_transfer PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_transfer COMMAND test_air_cfg_transfer)
  add_executable(test_air_cfg_transfer_bootstrap tests/test_air_cfg_transfer.c)
  target_link_libraries(test_air_cfg_transfer_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_transfer_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_transfer_bootstrap COMMAND test_air_cfg_transfer_bootstrap)
  add_executable(test_air_dom_gvn tests/test_air_dom_gvn.c)
  target_link_libraries(test_air_dom_gvn PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_dom_gvn COMMAND test_air_dom_gvn)
  add_executable(test_air_cfg_slot_join tests/test_air_cfg_slot_join.c)
  target_link_libraries(test_air_cfg_slot_join PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_slot_join COMMAND test_air_cfg_slot_join)
  add_executable(test_air_cfg_slot_join_bootstrap tests/test_air_cfg_slot_join.c)
  target_link_libraries(test_air_cfg_slot_join_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_slot_join_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_slot_join_bootstrap COMMAND test_air_cfg_slot_join_bootstrap)
  add_executable(test_air_cfg_bridge_branch tests/test_air_cfg_bridge_branch.c)
  target_link_libraries(test_air_cfg_bridge_branch PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_cfg_bridge_branch COMMAND test_air_cfg_bridge_branch)
  add_executable(test_air_cfg_bridge_branch_bootstrap tests/test_air_cfg_bridge_branch.c)
  target_link_libraries(test_air_cfg_bridge_branch_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_cfg_bridge_branch_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_cfg_bridge_branch_bootstrap COMMAND test_air_cfg_bridge_branch_bootstrap)
  if(TARGET air_generate_rewrite_rules)
    get_target_property(AIR_RULE_PYTHON air_optimizer_rule_adapter AIR_RULE_PYTHON)
    get_target_property(AIR_RULE_OUTPUT air_optimizer_rule_adapter AIR_RULE_OUTPUT)
    add_test(NAME air_rewrite_generator COMMAND "${AIR_RULE_PYTHON}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_optimizer_rule_generator.py"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_optimizer_rules.py"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/rules/optimizer.airrule"
      "${CMAKE_CURRENT_SOURCE_DIR}/include/air/bootstrap/rewrite_cfg.h"
      "${AIR_RULE_OUTPUT}/rewrite_cfg.h")
    add_test(NAME air_rewrite_inspector COMMAND "${AIR_RULE_PYTHON}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_optimizer_rule_inspector.py"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_optimizer_rules.py"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/rules/optimizer.airrule")
    # The repeated malformed-source checks share a Python process. Bound the
    # whole test in case a parser regression stalls one in-process call.
    set_tests_properties(air_rewrite_inspector PROPERTIES TIMEOUT 600)
    # The checked snapshots are the Python-free fallback: fail immediately
    # when they drift from the source instead of at a later consumer build.
    add_test(NAME air_rewrite_bootstrap_current COMMAND "${AIR_RULE_PYTHON}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_optimizer_rules.py"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/rules/optimizer.airrule"
      "${CMAKE_CURRENT_SOURCE_DIR}/include/air/bootstrap"
      --check
      --x64-div-packets
      "${CMAKE_CURRENT_SOURCE_DIR}/src/rules/drafts/x64-registers.airrule"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/rules/drafts/x64-register-cohort.airrule"
      --frame-reload-draft
      "${CMAKE_CURRENT_SOURCE_DIR}/src/rules/drafts/private-frame-load-reuse.airrule")
  endif()
  add_executable(test_air_sched tests/test_air_sched.c)
  target_link_libraries(test_air_sched PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_sched COMMAND test_air_sched)
  add_executable(test_air_sccp tests/test_air_sccp.c)
  target_link_libraries(test_air_sccp PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_sccp COMMAND test_air_sccp)
  if(UNIX AND NOT APPLE)
    add_executable(test_air_indirect_oom tests/test_air_indirect_oom.c)
    target_link_libraries(test_air_indirect_oom PRIVATE AIR::air)
    target_link_options(test_air_indirect_oom PRIVATE
      "-Wl,--wrap=malloc" "-Wl,--wrap=calloc" "-Wl,--wrap=realloc" "-Wl,--wrap=free")
    add_test(NAME air_indirect_oom COMMAND test_air_indirect_oom)
  endif()
  add_executable(test_air_sched_fuzz tests/test_air_sched_fuzz.c)
  target_link_libraries(test_air_sched_fuzz PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_sched_fuzz COMMAND test_air_sched_fuzz)
  add_executable(test_air_sched_operands tests/mc/verify_sched_operands.c)
  target_link_libraries(test_air_sched_operands PRIVATE AIR::headers)
  add_test(NAME air_sched_operands COMMAND test_air_sched_operands)
  # Exhaustive/adversarial harness against the real air/sort.h.
  add_executable(test_air_sort_verify tests/mc/verify_sort.c)
  target_link_libraries(test_air_sort_verify PRIVATE AIR::headers)
  add_test(NAME air_sort_verify COMMAND test_air_sort_verify)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    # Also force the portable node-power loop on compilers defining __int128.
    add_executable(test_air_sort_verify_portable tests/mc/verify_sort.c)
    target_compile_options(test_air_sort_verify_portable PRIVATE -U__SIZEOF_INT128__)
    target_link_libraries(test_air_sort_verify_portable PRIVATE AIR::headers)
    add_test(NAME air_sort_verify_portable COMMAND test_air_sort_verify_portable)
  endif()
  add_executable(test_air_tco tests/test_air_tco.c)
  target_link_libraries(test_air_tco PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_tco COMMAND test_air_tco)
  add_executable(test_air_interpret tests/test_air_interpret.c)
  target_link_libraries(test_air_interpret PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_interpret COMMAND test_air_interpret)
  add_executable(test_air_bytecode_run tests/test_air_bytecode_run.c)
  target_link_libraries(test_air_bytecode_run PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_bytecode_run COMMAND test_air_bytecode_run)
  # Measurement executable for validation cost on repeated AIRBC runs.
  add_executable(bench_air_bytecode_run tests/bench_air_bytecode_run.c)
  target_link_libraries(bench_air_bytecode_run PRIVATE AIR::air)
  add_executable(test_air_bytecode_memory tests/test_air_bytecode_memory.c)
  target_link_libraries(test_air_bytecode_memory PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_bytecode_memory COMMAND test_air_bytecode_memory)
  add_executable(test_air_interpret_calls tests/test_air_interpret_calls.c)
  target_link_libraries(test_air_interpret_calls PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_interpret_calls COMMAND test_air_interpret_calls)
  add_executable(test_bc_vm tests/test_bc_vm.c)
  target_link_libraries(test_bc_vm PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_bc_vm COMMAND test_bc_vm)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING)
    # Fault-inject every allocation in air_vm_create: a partial host-import
    # table must never be published as a successful address space.
    add_executable(test_vm_import_oom tests/test_vm_import_oom.c)
    target_link_libraries(test_vm_import_oom PRIVATE AIR::air)
    target_link_options(test_vm_import_oom PRIVATE
      "-Wl,--wrap=malloc" "-Wl,--wrap=calloc"
      "-Wl,--wrap=realloc" "-Wl,--wrap=free")
    add_test(NAME air_vm_import_oom COMMAND test_vm_import_oom)
  endif()
  # Measurement executables for guest heap allocation and VM dispatch cost.
  add_executable(bench_air_vm_heap tests/bench_air_vm_heap.c)
  target_link_libraries(bench_air_vm_heap PRIVATE AIR::air)
  add_executable(bench_air_vm_workload tests/bench_air_vm_workload.c)
  target_link_libraries(bench_air_vm_workload PRIVATE AIR::air)
  add_executable(bench_air_vm_memory tests/bench_air_vm_memory.c)
  target_link_libraries(bench_air_vm_memory PRIVATE AIR::air)
  add_executable(bench_air_vm_atomics tests/bench_air_vm_atomics.c)
  target_link_libraries(bench_air_vm_atomics PRIVATE AIR::air)
  if(TARGET airc AND Python3_Interpreter_FOUND)
    add_test(NAME air_vm_run_cli COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_airc_vm_run.py"
      "$<TARGET_FILE:airc>" "$<TARGET_FILE:test_bc_vm>")
  endif()
  if(TARGET airc AND Python3_Interpreter_FOUND)
    add_test(NAME airc_bytecode COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_airc_bytecode.py"
      "$<TARGET_FILE:airc>" "${CMAKE_CURRENT_SOURCE_DIR}/examples")
  endif()
  if(NOT CMAKE_CROSSCOMPILING AND Python3_Interpreter_FOUND)
    add_executable(test_air_posit_oracle tests/posit/posit_probe.c)
    target_link_libraries(test_air_posit_oracle PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_posit_oracle COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/posit/oracle.py" "$<TARGET_FILE:test_air_posit_oracle>")
    # Single-threaded (PROCESSORS stays at its default of 1) but expensive:
    # measured ~12 s standalone and ~37 s during a full `ctest -j16` on a
    # loaded host. Allow ~24x the standalone cost so parallel load reports a
    # real failure instead of a timeout.
    set_tests_properties(air_posit_oracle PROPERTIES TIMEOUT 300)
    add_executable(test_air_posit_math tests/posit/posit_math_probe.c)
    target_link_libraries(test_air_posit_math PRIVATE ${AIR_TEST_LIBRARY} m)
    add_test(NAME air_posit_math COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/posit/check_math.py" "$<TARGET_FILE:test_air_posit_math>")
    set_tests_properties(air_posit_math PROPERTIES TIMEOUT 90)
    add_executable(test_air_posit_text tests/posit/test_posit_text.c)
    target_link_libraries(test_air_posit_text PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_posit_text COMMAND test_air_posit_text)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    add_executable(test_air_posit_inline tests/posit/posit_inline_probe.c)
    target_link_libraries(test_air_posit_inline PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_posit_inline COMMAND test_air_posit_inline)
  endif()
  add_executable(test_air_tier tests/test_air_tier.c)
  target_link_libraries(test_air_tier PRIVATE ${AIR_TEST_LIBRARY} $<$<BOOL:${Threads_FOUND}>:Threads::Threads>)
  add_test(NAME air_tier COMMAND test_air_tier)
  add_executable(test_air_tier_abi tests/test_air_tier_abi.c)
  target_link_libraries(test_air_tier_abi PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_tier_abi COMMAND test_air_tier_abi)
  add_executable(test_air_x64_observe tests/test_air_x64_observe.c)
  target_link_libraries(test_air_x64_observe PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_x64_observe COMMAND test_air_x64_observe)
  add_executable(test_air_tier_observer tests/test_air_tier_observer.c)
  target_link_libraries(test_air_tier_observer PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_tier_observer COMMAND test_air_tier_observer)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND Threads_FOUND
     AND NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    add_executable(test_air_tier_prepare tests/test_air_tier_prepare.c)
    target_link_libraries(test_air_tier_prepare PRIVATE ${AIR_TEST_LIBRARY} Threads::Threads)
    add_test(NAME air_tier_prepare COMMAND test_air_tier_prepare)
    set_tests_properties(air_tier_prepare PROPERTIES TIMEOUT 20)
    # Give this cooperative test its own Tier-1 bridge; ordinary libair
    # does not gain a dependency on the interpreter or the prototype queue.
    add_executable(test_air_tier_owner_queue
      tests/test_air_tier_owner_queue.c tools/tier_owner_queue.c src/tier.c)
    target_compile_definitions(test_air_tier_owner_queue PRIVATE AIR_TIER_OWNER_QUEUE_TEST=1)
    target_link_libraries(test_air_tier_owner_queue PRIVATE ${AIR_TEST_LIBRARY} Threads::Threads)
    add_test(NAME air_tier_owner_queue COMMAND test_air_tier_owner_queue)
    set_tests_properties(air_tier_owner_queue PROPERTIES TIMEOUT 20)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND Threads_FOUND
     AND NOT CMAKE_CROSSCOMPILING)
    add_executable(test_air_mc_tier_pgo tests/mc/mc_air_tier_pgo.c)
    target_link_libraries(test_air_mc_tier_pgo PRIVATE ${AIR_TEST_LIBRARY} Threads::Threads)
    add_test(NAME air_mc_tier_pgo COMMAND test_air_mc_tier_pgo)
    set_tests_properties(air_mc_tier_pgo PROPERTIES LABELS "model-check" TIMEOUT 60)
  endif()
  add_executable(test_risc_asm_pins tests/test_risc_asm_pins.c)
  target_link_libraries(test_risc_asm_pins PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_risc_asm_pins COMMAND test_risc_asm_pins)
  add_executable(test_s390x tests/test_s390x.c)
  target_link_libraries(test_s390x PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_s390x COMMAND test_s390x)
  add_executable(test_risc_abi_profile tests/test_risc_abi_profile.c)
  target_link_libraries(test_risc_abi_profile PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_risc_abi_profile COMMAND test_risc_abi_profile)
  add_executable(test_stack_machine_abi tests/test_stack_machine_abi.c)
  target_link_libraries(test_stack_machine_abi PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_stack_machine_abi COMMAND test_stack_machine_abi)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING
     AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    add_executable(test_x64_scalar_sinks tests/test_x64_scalar_sinks.c)
    target_link_libraries(test_x64_scalar_sinks PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_scalar_sinks COMMAND test_x64_scalar_sinks)
    add_executable(test_x64_frame_xor tests/test_x64_frame_xor.c)
    target_link_libraries(test_x64_frame_xor PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_frame_xor COMMAND test_x64_frame_xor)
    add_executable(test_x64_field_address tests/test_x64_field_address.c)
    target_link_libraries(test_x64_field_address PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_field_address COMMAND test_x64_field_address)
    add_executable(test_x64_flags_copy tests/test_x64_flags_copy.c)
    target_link_libraries(test_x64_flags_copy PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_flags_copy COMMAND test_x64_flags_copy)
    add_executable(test_x64_global_alloc tests/test_x64_global_alloc.c)
    target_link_libraries(test_x64_global_alloc PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_global_alloc COMMAND test_x64_global_alloc)
    add_executable(test_x64_bucket_layout tests/test_x64_bucket_layout.c)
    target_link_libraries(test_x64_bucket_layout PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_bucket_layout COMMAND test_x64_bucket_layout)
    add_executable(test_x64_icache_layout tests/test_x64_icache_layout.c)
    target_link_libraries(test_x64_icache_layout PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_icache_layout COMMAND test_x64_icache_layout)
    add_executable(test_function_layout tests/test_function_layout.c)
    target_link_libraries(test_function_layout PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_function_layout COMMAND test_function_layout)
    add_executable(test_x64_call_home tests/test_x64_call_home.c)
    target_link_libraries(test_x64_call_home PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_call_home COMMAND test_x64_call_home)
    add_executable(test_x64_opt_target_guard tests/test_x64_opt_target_guard.c)
    target_link_libraries(test_x64_opt_target_guard PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_opt_target_guard COMMAND test_x64_opt_target_guard)
    add_executable(test_x64_graph_alloc tests/test_x64_graph_alloc.c)
    target_link_libraries(test_x64_graph_alloc PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_graph_alloc COMMAND test_x64_graph_alloc)
    add_executable(test_x64_asm_clobbers tests/test_x64_asm_clobbers.c)
    target_link_libraries(test_x64_asm_clobbers PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_asm_clobbers COMMAND test_x64_asm_clobbers)
    add_executable(test_x64_pick_temps tests/test_x64_pick_temps.c)
    target_link_libraries(test_x64_pick_temps PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_pick_temps COMMAND test_x64_pick_temps)
    add_executable(test_x64_header_hygiene tests/test_x64_header_hygiene.c)
    target_link_libraries(test_x64_header_hygiene PRIVATE ${AIR_TEST_LIBRARY})
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(test_x64_header_hygiene PRIVATE -Wall -Werror=unused-function)
    endif()
    add_test(NAME air_x64_header_hygiene COMMAND test_x64_header_hygiene)
    add_executable(test_x64_varargs_register tests/test_x64_varargs_register.c)
    target_link_libraries(test_x64_varargs_register PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_varargs_register COMMAND test_x64_varargs_register)
    set_tests_properties(air_x64_varargs_register PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(test_x64_ms_vararg_transport tests/test_x64_ms_vararg_transport.c)
    target_link_libraries(test_x64_ms_vararg_transport PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_ms_vararg_transport COMMAND test_x64_ms_vararg_transport)
    set_tests_properties(air_x64_ms_vararg_transport PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(test_x64_icall_pinned tests/test_x64_icall_pinned.c)
    target_link_libraries(test_x64_icall_pinned PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_icall_pinned COMMAND test_x64_icall_pinned)
    add_executable(test_x64_win64_stkprobe tests/test_x64_win64_stkprobe.c)
    target_link_libraries(test_x64_win64_stkprobe PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_x64_win64_stkprobe COMMAND test_x64_win64_stkprobe)
    add_executable(test_f32 tests/test_f32.c)
    target_link_libraries(test_f32 PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_f32 COMMAND test_f32)
  endif()

  if(AIR_BUILD_TOOLS)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    find_program(AIR_NODE node)
    if(AIR_NODE)
      foreach(target IN ITEMS wasm32 wasm64)
        add_test(NAME "air_practical_${target}" COMMAND "${AIR_NODE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_practical_examples.mjs" "$<TARGET_FILE:airc>"
          "${CMAKE_CURRENT_SOURCE_DIR}/examples" "${target}")
        set_tests_properties("air_practical_${target}" PROPERTIES SKIP_RETURN_CODE 77)
      endforeach()
      foreach(target IN ITEMS wasm32 wasm64)
        add_test(NAME air_${target}_loops COMMAND "${AIR_NODE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_loops.mjs" "$<TARGET_FILE:airc>" "${target}")
        # Node+Wasm runs in ~0.2 s alone; 30 s was too tight under -j16.
        set_tests_properties(air_${target}_loops PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
      endforeach()
      add_test(NAME air_wasm_mask COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_mask.mjs" "$<TARGET_FILE:airc>")
      add_test(NAME air_wasm_fill COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_fill.mjs" "$<TARGET_FILE:airc>")
      set_tests_properties(air_wasm_fill PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_wasm_switch COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_switch.mjs" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/switch.air")
      add_test(NAME air_wasm64 COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm64.mjs" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air")
      # Hangs used to be possible in the emitted loop; fail instead.
      set_tests_properties(air_wasm64 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
      add_test(NAME air_wasm_frame COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_frame.mjs" "$<TARGET_FILE:airc>")
      set_tests_properties(air_wasm_frame PROPERTIES SKIP_RETURN_CODE 77)
      add_executable(emit_wasm_poll tests/emit_wasm_poll.c)
      target_link_libraries(emit_wasm_poll PRIVATE ${AIR_TEST_LIBRARY})
      add_test(NAME air_wasm64_aux COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_aux.mjs" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air" "$<TARGET_FILE:emit_wasm_poll>")
      set_tests_properties(air_wasm64_aux PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_wasm32 COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm64.mjs" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air" wasm32)
      set_tests_properties(air_wasm32 PROPERTIES TIMEOUT 300)
    endif()
    set(AIR_TEXT_RUN_ARGS "")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING)
      if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
        set(AIR_TEXT_NATIVE "x64-sysv;x64-win64")
        foreach(target IN ITEMS x64-sysv x64-win64)
          add_test(NAME "air_vector_${target}" COMMAND "${CMAKE_COMMAND}" -E env
            "CC=${CMAKE_C_COMPILER}" sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vector.sh"
            "$<TARGET_FILE:airc>" "${target}")
        endforeach()

      elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(AIR_TEXT_NATIVE "aarch64")
      elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(AIR_TEXT_NATIVE "rv64")
      endif()
      if(AIR_TEXT_NATIVE)
        add_executable(test_practical_run tests/test_practical_run.c)
        add_test(NAME air_practical_native COMMAND "${CMAKE_COMMAND}"
          "-DAIRC=$<TARGET_FILE:airc>" "-DRUNNER=$<TARGET_FILE:test_practical_run>"
          "-DEXAMPLES=${CMAKE_CURRENT_SOURCE_DIR}/examples"
          "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/air-practical" "-DNATIVE=${AIR_TEXT_NATIVE}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/practical_examples.cmake")
        add_executable(test_text_run tests/test_text_run.c)
        add_executable(test_full_run tests/test_full_run.c)
        set(AIR_TEXT_RUN_ARGS "-DRUNNER=$<TARGET_FILE:test_text_run>"
          "-DFULL_RUNNER=$<TARGET_FILE:test_full_run>")
      endif()
    endif()
    add_test(NAME air_text COMMAND "${CMAKE_COMMAND}"
      "-DAIRC=$<TARGET_FILE:airc>" "-DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air"
      "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/air-text-test"
      "-DNATIVE=${AIR_TEXT_NATIVE}" ${AIR_TEXT_RUN_ARGS}
      -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/text.cmake")
  endif()
  set(AIR_TESTS air_cfg air_flow air_flow_freq air_loop_info air_loop_call_tables air_iv_sr air_loop_unswitch air_pass_state air_ra_residency air_inline air_sort air_sort_merge air_ssa risc_offsets risc_frame_vars risc_o2_codegen arm64_logical_fields)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
      list(APPEND AIR_TESTS arm64_isel)
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
      list(APPEND AIR_TESTS rv64_ssa_pool)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      list(APPEND AIR_TESTS air_cross_alloc air_cross_fixedpoint a64_cross)
    endif()
  endif()
  foreach(name IN LISTS AIR_TESTS)
    add_executable(test_${name} tests/test_${name}.c)
    # Header-driven tests may reach layout helpers whose ABI scope lives in
    # the library (src/abi_profile.c), so link the library, not only headers.
    # --wrap must resolve the library's allocation calls at the final link.
    if(name STREQUAL "air_cross_alloc" OR name STREQUAL "a64_cross")
      target_link_libraries(test_${name} PRIVATE AIR::air)
    else()
      target_link_libraries(test_${name} PRIVATE ${AIR_TEST_LIBRARY})
    endif()
    add_test(NAME ${name} COMMAND test_${name})
  endforeach()
  if(TARGET test_air_loop_info)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(test_air_loop_info PRIVATE -Wall -Wextra -Werror=unused-function)
    endif()
  endif()
  if(TARGET test_air_iv_sr)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(test_air_iv_sr PRIVATE -Wall -Wextra -Werror=unused-function)
    endif()
  endif()
  if(TARGET test_air_loop_unswitch)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(test_air_loop_unswitch PRIVATE -Wall -Wextra -Werror=unused-function)
    endif()
  endif()
  if(TARGET test_air_pass_state)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(test_air_pass_state PRIVATE -Wall -Wextra -Werror=unused-function)
    endif()
  endif()
  add_executable(test_air_ssa_ir tests/test_air_ssa_ir.c)
  target_link_libraries(test_air_ssa_ir PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_ssa_ir COMMAND test_air_ssa_ir)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_air_ssa_ir PRIVATE -Wall -Wextra -Werror=unused-function)
  endif()
  add_executable(test_air_ssa_opt tests/test_air_ssa_opt.c)
  target_link_libraries(test_air_ssa_opt PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_ssa_opt COMMAND test_air_ssa_opt)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_air_ssa_opt PRIVATE -Wall -Wextra -Werror=unused-function)
  endif()
  if(TARGET test_air_cross_fixedpoint)
    add_executable(test_air_cross_fixedpoint_high tests/test_air_cross_fixedpoint.c)
    target_compile_definitions(test_air_cross_fixedpoint_high PRIVATE AIR_EXPERIMENT_SSA_FP_MIN_SEEDS=8)
    target_link_libraries(test_air_cross_fixedpoint_high PRIVATE ${AIR_TEST_LIBRARY})
    add_test(NAME air_cross_fixedpoint_high COMMAND test_air_cross_fixedpoint_high)
  endif()
  if(TARGET test_risc_o2_codegen AND Python3_EXECUTABLE)
    add_test(NAME air_risc_o2_qemu COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_risc_o2_qemu.py" "$<TARGET_FILE:test_risc_o2_codegen>")
    set_tests_properties(air_risc_o2_qemu PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
  endif()
  if(TARGET test_air_cross_alloc)
    target_link_options(test_air_cross_alloc PRIVATE "LINKER:--wrap=malloc" "LINKER:--wrap=calloc" "LINKER:--wrap=realloc")
    target_link_options(test_a64_cross PRIVATE "LINKER:--wrap=calloc")
    if(TARGET aircc AND Python3_EXECUTABLE)
      add_test(NAME air_c23_a64_cross COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/a64_cross.py" "$<TARGET_FILE:aircc>" "$<TARGET_FILE:test_a64_cross>")
    endif()
  endif()
  add_executable(test_air_atomic_rmw_wire tests/test_atomic_rmw_wire.c)
  target_link_libraries(test_air_atomic_rmw_wire PRIVATE AIR::headers)
  add_test(NAME air_atomic_rmw_wire COMMAND test_air_atomic_rmw_wire)
  add_executable(test_air_shift_rotate_wire tests/test_shift_rotate_wire.c)
  target_link_libraries(test_air_shift_rotate_wire PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_shift_rotate_wire COMMAND test_air_shift_rotate_wire)
  add_executable(test_air_asm_contract tests/test_air_asm_contract.c)
  target_link_libraries(test_air_asm_contract PRIVATE ${AIR_TEST_LIBRARY} Threads::Threads)
  add_test(NAME air_asm_contract COMMAND test_air_asm_contract)
  add_executable(test_air_local tests/test_air_local.c)
  target_link_libraries(test_air_local PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_local COMMAND test_air_local)
  add_executable(test_air_demand_bits_experiment tests/test_air_demand_bits_experiment.c)
  target_link_libraries(test_air_demand_bits_experiment PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_demand_bits_experiment COMMAND test_air_demand_bits_experiment)
  add_executable(test_air_local_bootstrap tests/test_air_local.c)
  target_link_libraries(test_air_local_bootstrap PRIVATE ${AIR_TEST_LIBRARY})
  target_compile_definitions(test_air_local_bootstrap PRIVATE AIR_FORCE_BOOTSTRAP_RULES=1)
  add_test(NAME air_local_bootstrap COMMAND test_air_local_bootstrap)

  # Original Dyalog-referenced dense APL prototype frontend (`apl/`) targeting AIR.
  add_library(airpl_core STATIC
    apl/bignum.c
    apl/foreign.c
    apl/names.c
    apl/array.c
    apl/parse.c
    apl/eval.c
    apl/idioms.c
    apl/air_jit.c
  )
  target_include_directories(airpl_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/apl")
  target_link_libraries(airpl_core PUBLIC AIR::air)
  option(AIR_APL_ENABLE_FFI "Enable AIRPL explicit local scalar native calls (libffi, POSIX)" OFF)
  if(AIR_APL_ENABLE_FFI)
    if(NOT UNIX OR CMAKE_CROSSCOMPILING)
      message(FATAL_ERROR "AIRPL FFI is supported only in native POSIX builds")
    endif()
    find_path(AIR_APL_FFI_INCLUDE_DIR ffi.h REQUIRED)
    find_library(AIR_APL_FFI_LIBRARY NAMES ffi REQUIRED)
    target_include_directories(airpl_core PRIVATE "${AIR_APL_FFI_INCLUDE_DIR}")
    target_compile_definitions(airpl_core PRIVATE AIR_APL_ENABLE_FFI=1)
    target_link_libraries(airpl_core PRIVATE "${AIR_APL_FFI_LIBRARY}" ${CMAKE_DL_LIBS})
  endif()
  if(UNIX AND NOT APPLE)
    target_link_libraries(airpl_core PUBLIC m)
  endif()
  add_executable(airpl apl/main.c apl/repl.c)
  target_link_libraries(airpl PRIVATE airpl_core)
  add_executable(test_air_svec tests/test_svec.c)
  target_link_libraries(test_air_svec PRIVATE ${AIR_TEST_LIBRARY})
  if(NOT MSVC)
    target_link_libraries(test_air_svec PRIVATE m)
  endif()
  add_test(NAME air_svec COMMAND test_air_svec)
  add_executable(test_air_simd_canon tests/test_air_simd_canon.c)
  target_link_libraries(test_air_simd_canon PRIVATE ${AIR_TEST_LIBRARY})
  add_test(NAME air_simd_canon COMMAND test_air_simd_canon)
  add_executable(test_air_apl apl/test_apl.c)
  target_link_libraries(test_air_apl PRIVATE airpl_core)
  add_test(NAME air_apl COMMAND test_air_apl
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/dyalog_conformance.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/cbqn_uiua_ported.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/apl_stress.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/growler_k_ported.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/frontend_semantics.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/structural_axes.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/major_cells.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/simple_index.apltest"
           "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/simple_index_set.apltest")
  if(Python3_Interpreter_FOUND)
    if(UNIX)
      add_test(NAME air_apl_repl_pty COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/repl_pty.py" "$<TARGET_FILE:airpl>")
    endif()
    if(AIR_APL_ENABLE_FFI)
      add_library(air_apl_ffi_fixture MODULE apl/tests/ffi_fixture.c)
      add_test(NAME air_apl_ffi COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/foreign.py" "$<TARGET_FILE:airpl>" "$<TARGET_FILE:air_apl_ffi_fixture>")
    else()
      add_test(NAME air_apl_ffi_disabled COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/foreign.py" "$<TARGET_FILE:airpl>")
    endif()
    add_test(NAME air_apl_workspace_names COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/workspace_names.py" "$<TARGET_FILE:airpl>")
    add_test(NAME air_apl_major_cells_oracle COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/major_cells_oracle.py" "$<TARGET_FILE:airpl>")
    add_test(NAME air_apl_index_oracle COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/index_oracle.py" "$<TARGET_FILE:airpl>")
    add_test(NAME air_apl_exact_sum_grid COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/exact_sum_grid.py" "$<TARGET_FILE:airpl>")
    add_test(NAME air_apl_fold_order COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/fold_order.py" "$<TARGET_FILE:airpl>")
    add_test(NAME air_apl_frontend_effect_trace
      COMMAND "${Python3_EXECUTABLE}"
              "${CMAKE_CURRENT_SOURCE_DIR}/apl/tests/frontend_effect_trace.py"
              "$<TARGET_FILE:airpl>")
    add_test(NAME air_apl_idioms_current
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_apl_idioms.py"
              --check "${CMAKE_CURRENT_SOURCE_DIR}/apl/idioms.rules"
              "${CMAKE_CURRENT_SOURCE_DIR}/apl/idioms_gen.h")
  endif()

  # Checked-in generated tables must match their generators. The generators
  # live in the monorepo root tools/ directory, which a standalone AIR export
  # does not have, so skip the checks there.
  set(AIR_MONOREPO_TOOLS "${CMAKE_CURRENT_SOURCE_DIR}/tools")
  if(Python3_Interpreter_FOUND AND EXISTS "${AIR_MONOREPO_TOOLS}/gen_x64_opcodes.py")
    foreach(mode IN ITEMS generate-guest generate-legacy generate-vex)
      add_test(NAME air_generated_x64_${mode}
        COMMAND "${Python3_EXECUTABLE}" "${AIR_MONOREPO_TOOLS}/gen_x64_opcodes.py" ${mode} --check)
    endforeach()
    add_test(NAME air_generated_aarch64_guest_rows
      COMMAND "${Python3_EXECUTABLE}" "${AIR_MONOREPO_TOOLS}/gen_aarch64_guest_rows.py" --check)
  endif()

  # One label for the bootstrap-embedding gate CI runs: every executed snapshot
  # variant, the cross-embedding decision comparison, and the snapshot drift
  # check. New *_bootstrap tests join it automatically.
  get_property(air_registered_tests DIRECTORY PROPERTY TESTS)
  foreach(air_test IN LISTS air_registered_tests)
    if(air_test MATCHES "_bootstrap$" OR
       air_test STREQUAL "air_rule_embedding_differential" OR
       air_test STREQUAL "air_rewrite_bootstrap_current")
      set_property(TEST "${air_test}" APPEND PROPERTY LABELS airrules_embedding)
    endif()
  endforeach()
  # Keep assert() active in test executables even in Release (-DNDEBUG).
  # Many tests express every check as an assertion, and a producer whose only
  # write is inside assert() otherwise exits successfully with an empty
  # artifact. Product targets keep the build type's flags.
  set(AIR_PRODUCT_TARGETS air air_test_shared air_headers air_optimizer_rule_adapter
    aircc_posit aircc_host_allocator airc aircc airc23-fe airc23_wasi_core airc23_native_core airc23_fe_embedded airfmt airpl_core airpl)
  get_property(air_directory_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(air_target IN LISTS air_directory_targets)
    if(air_target IN_LIST AIR_PRODUCT_TARGETS)
      continue()
    endif()
    get_target_property(air_target_type ${air_target} TYPE)
    if(air_target_type MATCHES "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|OBJECT_LIBRARY|MODULE_LIBRARY)$")
      target_compile_options(${air_target} PRIVATE
        $<$<C_COMPILER_ID:MSVC>:/UNDEBUG>
        $<$<NOT:$<C_COMPILER_ID:MSVC>>:-UNDEBUG>)
    endif()
  endforeach()
endif()
