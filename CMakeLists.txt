cmake_minimum_required(VERSION 3.16)
project(air VERSION 0.1.0 LANGUAGES C)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(AIR_TOP_LEVEL OFF)
set(AIR_TESTS_DEFAULT OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(AIR_TOP_LEVEL ON)
  include(CTest)
  set(AIR_TESTS_DEFAULT ${BUILD_TESTING})
endif()
option(AIR_BUILD_TOOLS "Build the airc command-line tool" ${AIR_TOP_LEVEL})
option(AIR_BUILD_C23 "Build the experimental AIR C23 compiler" OFF)
option(AIR_BUILD_TESTS "Build AIR tests" ${AIR_TESTS_DEFAULT})
option(AIR_ENABLE_E2K_BACKEND "Build the experimental e2k code emitter" OFF)

add_library(air_headers INTERFACE)
set_target_properties(air_headers PROPERTIES EXPORT_NAME headers)
target_include_directories(air_headers INTERFACE
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_compile_features(air_headers INTERFACE c_std_11)
option(AIR_EXPERIMENTAL_EDGE_PLACEMENT "Sink pure expressions into their sole demanding edge" OFF)
if(AIR_EXPERIMENTAL_EDGE_PLACEMENT)
  target_compile_definitions(air_headers INTERFACE AIR_ENABLE_EDGE_PLACEMENT=1)
endif()
add_library(AIR::headers ALIAS air_headers)

add_library(air STATIC src/abi_profile.c src/air.c src/bc_vm.c src/cir.c
  src/bytecode.c src/bytecode_bundle.c src/bytecode_run.c src/interpret.c
  src/interpret_bundle.c src/posit.c src/posit_math.c src/pgo.c src/sched.c
  src/tier.c src/x64_sysv.c src/x64_win64.c src/x64_opcode_rows.c src/risc.c
  src/s390x.c src/text.c src/wasm.c src/jvm.c)
if(AIR_ENABLE_E2K_BACKEND)
  include(cmake/E2kBackend.cmake)
  air_attach_e2k_backend(air)
endif()
target_link_libraries(air PUBLIC AIR::headers)
if(UNIX)
  target_link_libraries(air PUBLIC m)
endif()
find_package(Threads QUIET)
if(Threads_FOUND)
  target_link_libraries(air PUBLIC Threads::Threads)
endif()
add_library(AIR::air ALIAS air)

if(AIR_BUILD_TOOLS)
  add_executable(airc tools/airc.c)
  target_link_libraries(airc PRIVATE AIR::air)
  install(TARGETS airc RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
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
install(DIRECTORY runtime/java/air DESTINATION "${CMAKE_INSTALL_DATADIR}/air/jvm")
install(DIRECTORY runtime/java22/air DESTINATION "${CMAKE_INSTALL_DATADIR}/air/jvm-java22")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/air")
install(EXPORT AIRTargets NAMESPACE AIR:: DESTINATION "${AIR_CMAKE_DIR}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/AIRConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/AIRConfigVersion.cmake" DESTINATION "${AIR_CMAKE_DIR}")

if(AIR_BUILD_TESTS)
  enable_testing()
  if(AIR_BUILD_C23)
    add_test(NAME air_c23_native_frontend COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_smoke.py" "${CMAKE_CURRENT_BINARY_DIR}/aircc")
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
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/c23/native_driver_test.py" "${CMAKE_CURRENT_BINARY_DIR}/aircc")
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
    add_test(NAME air_c23_llvm_multilink COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/llvm_multilink.py" "$<TARGET_FILE:aircc>")
    set_tests_properties(air_c23_llvm_multilink PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 150)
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
    add_executable(air_c23_thin_cache_test tests/c23/thin_cache_cli.c tools/c23/thin_cache.c)
    add_test(NAME air_c23_thin_cache COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/thin_cache.py" "$<TARGET_FILE:air_c23_thin_cache_test>"
      "${CMAKE_C_COMPILER}")
    add_executable(air_c23_thin_index_test tests/c23/thin_index_cli.c tools/c23/thin_index.c)
    add_test(NAME air_c23_thin_index COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/thin_index.py" "$<TARGET_FILE:airc23-fe>"
      "$<TARGET_FILE:air_c23_thin_index_test>" "${CMAKE_C_COMPILER}")
    foreach(vendor_lto IN ITEMS gcc full thin)
      add_test(NAME air_c23_foreign_lto_${vendor_lto} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_foreign_lto.py" "$<TARGET_FILE:aircc>" "${vendor_lto}")
      set_tests_properties(air_c23_foreign_lto_${vendor_lto} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
    add_test(NAME air_c23_native_lto COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_lto.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_thin_jobs COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_thin_jobs.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_native_lto_modes COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_lto_modes.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_native_lto_objects COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_lto_objects.py" "$<TARGET_FILE:aircc>")
    add_executable(air_c23_full_artifact_unit tests/c23/full_artifact_unit.c tools/c23/frontend/cir_full_artifact.c)
    target_compile_features(air_c23_full_artifact_unit PRIVATE c_std_11)
    target_include_directories(air_c23_full_artifact_unit PRIVATE tools/c23/frontend ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME air_c23_native_full_artifact_format COMMAND "$<TARGET_FILE:air_c23_full_artifact_unit>")
    add_test(NAME air_c23_native_full_lto_cfg COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/full_lto_cfg.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_ias_lto_routes COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/full_lto_cfg.py" "$<TARGET_FILE:aircc>"
      "${CMAKE_C_COMPILER}" --integrated-as)
    add_test(NAME air_c23_native_full_lto COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/full_lto.py" "$<TARGET_FILE:aircc>" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_asm_side_sections COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/asm_side_sections.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_asm_weak_movabs COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm-weak-movabs/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_gnuc_compat COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/gnuc_compat.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc")
    add_test(NAME air_c23_native_wide COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wide_native.py"
      --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --host-cc "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_wide_float COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/wide_float_native.py"
      --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --host-cc "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_static_const_init COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/static-const-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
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
    add_test(NAME air_c23_native_gnu_v4sf_sysv COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu-v4sf-sysv/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_complex_float COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/complex-native/check.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}")
    add_test(NAME air_c23_native_complex_real COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/complex-native/real.sh"
      "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${CMAKE_C_COMPILER}" "${Python3_EXECUTABLE}")
    add_test(NAME air_c23_native_memory_builtins COMMAND sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/memory-native/check.sh"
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
    find_program(AIR_C23_GCC_REFERENCE gcc)
    if(AIR_C23_GCC_REFERENCE)
      add_test(NAME air_c23_native_gnu_inline_u128 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gnu_inline_u128.py"
        "$<TARGET_FILE:aircc>" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_x64_bmi COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_bmi.py"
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
      add_test(NAME air_c23_native_sibling_calls COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/direct/sibling_calls.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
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
      add_test(NAME air_c23_x64_add_immediate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_add_immediate.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_store_immediate COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_store_immediate.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_x64_dead_call_result COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/x64_dead_call_result.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_global_rsp COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/global-rsp/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_overflow COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/overflow_native.py"
        --cc "${CMAKE_CURRENT_BINARY_DIR}/aircc" --gcc "${AIR_C23_GCC_REFERENCE}" --random 16)
      add_test(NAME air_c23_native_inline COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_inline.py"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc")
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
      add_test(NAME air_c23_native_tls COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/tls/run.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
      add_test(NAME air_c23_native_aggregate COMMAND sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native-aggregate/test.sh"
        "${CMAKE_CURRENT_BINARY_DIR}/aircc" "${AIR_C23_GCC_REFERENCE}")
    endif()
    add_executable(air_c23_asm_register_effects_test
      tests/c23/frontend/asm_register_effects.c tools/c23/frontend/asm_registers.c)
    target_include_directories(air_c23_asm_register_effects_test PRIVATE tools/c23/frontend)
    add_test(NAME air_c23_asm_register_effects COMMAND air_c23_asm_register_effects_test)
    if(AIR_C23_GCC_REFERENCE)
      add_test(NAME air_c23_asm_record_input COMMAND "${CMAKE_COMMAND}" -E env
        "AIR_C23_GCC_REFERENCE=${AIR_C23_GCC_REFERENCE}"
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/asm_record_input.py"
        "$<TARGET_FILE:aircc>")
    endif()
    add_test(NAME air_c23_native_lexical COMMAND "${CMAKE_COMMAND}" -E env
      "AIR_C23_FRONTEND=$<TARGET_FILE:airc23-fe>"
      "AIRC23_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/tools/c23/frontend/include"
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
    add_test(NAME air_c23_scoped_mem2reg_default COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/scoped_mem2reg_default.py" "$<TARGET_FILE:aircc>")
    add_test(NAME air_c23_native_preprocessing COMMAND "${CMAKE_COMMAND}" -E env
      "AIRC23_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/tools/c23/frontend/include"
      "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/native_pp.py"
      --cc "$<TARGET_FILE:airc23-fe>")
    add_executable(air_c23_pp_probe tests/c23/frontend/pp_probe.c
      tools/c23/frontend/common.c tools/c23/frontend/lex.c tools/c23/frontend/pp.c)
    target_include_directories(air_c23_pp_probe PRIVATE tools/c23/frontend)
    target_link_libraries(air_c23_pp_probe PRIVATE AIR::headers)
    target_compile_features(air_c23_pp_probe PRIVATE c_std_11)
    add_test(NAME air_c23_pp_conformance COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/pp_conformance.py"
      --probe "$<TARGET_FILE:air_c23_pp_probe>")
    add_test(NAME air_c23_pp_stdc_predef COMMAND "${CMAKE_COMMAND}" -E env
      "AIRC23_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/tools/c23/frontend/include"
      "$<TARGET_FILE:airc23-fe>" -std=c23 -E -o /dev/null
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/frontend/pp_stdc_predef.c")
    add_test(NAME air_c23_clang_audit_harness COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/clang/full_test.py")
    add_test(NAME air_c23_provenance_harness COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/realbuild/clean_project_gate_test.py")
    add_test(NAME air_c23_gcc_harness COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gcc_suite_test.py")
    add_test(NAME air_c23_gcc_dejagnu_selector COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/c23/gcc_dejagnu_test.py")
  endif()
  add_executable(air_emit examples/emit.c)
  target_link_libraries(air_emit PRIVATE AIR::air)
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
    target_link_libraries(test_e2k_backend PRIVATE AIR::air)
    add_test(NAME air_e2k_backend COMMAND test_e2k_backend)
    if(AIR_EXPERIMENTAL_E2K_SSA)
      add_executable(test_e2k_ssa tests/test_e2k_ssa.c)
      target_link_libraries(test_e2k_ssa PRIVATE AIR::air)
      add_test(NAME air_e2k_ssa COMMAND test_e2k_ssa)
    endif()
    if(AIR_EXPERIMENTAL_E2K_UNROLL)
      add_executable(test_e2k_unroll tests/test_e2k_unroll.c)
      target_link_libraries(test_e2k_unroll PRIVATE AIR::air)
      add_test(NAME air_e2k_unroll COMMAND test_e2k_unroll)
    endif()
    if(AIR_EXPERIMENTAL_E2K_PACKED)
      add_executable(test_e2k_packed tests/test_e2k_packed.c)
      target_link_libraries(test_e2k_packed PRIVATE AIR::air)
      add_test(NAME air_e2k_packed COMMAND test_e2k_packed)
      add_executable(test_e2k_qp_clusters tests/test_e2k_qp_clusters.c)
      target_link_libraries(test_e2k_qp_clusters PRIVATE AIR::air)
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
      target_link_libraries(test_e2k_thunk PRIVATE AIR::air air_e2k_test_gateway m)
      add_test(NAME air_e2k_thunk COMMAND test_e2k_thunk)
      add_executable(test_e2k_arith tests/test_e2k_arith.c)
      air_apply_e2k_options(test_e2k_arith)
      target_link_libraries(test_e2k_arith PRIVATE AIR::air air_e2k_test_gateway m)
      add_test(NAME air_e2k_arith COMMAND test_e2k_arith)
      add_executable(test_e2k_task tests/test_e2k_task.c src/e2k_thunk.c)
      air_apply_e2k_options(test_e2k_task)
      target_link_libraries(test_e2k_task PRIVATE AIR::air air_e2k_test_gateway m)
      add_test(NAME air_e2k_task COMMAND test_e2k_task)
    endif()
  endif()

  add_executable(test_api tests/test_api.c)
  target_link_libraries(test_api PRIVATE AIR::air)
  add_test(NAME air_api COMMAND test_api)
  add_executable(test_text_api tests/test_text_api.c)
  target_link_libraries(test_text_api PRIVATE AIR::air)
  add_test(NAME air_text_api COMMAND test_text_api)
  add_executable(test_full_text tests/test_full_text.c)
  target_link_libraries(test_full_text PRIVATE AIR::air)
  add_test(NAME air_full_text COMMAND test_full_text)
  add_executable(test_air_placement tests/test_air_placement.c)
  target_link_libraries(test_air_placement PRIVATE AIR::air)
  add_test(NAME air_placement COMMAND test_air_placement)
  add_executable(test_arm_index tests/test_arm_index.c)
  target_link_libraries(test_arm_index PRIVATE AIR::air)
  add_test(NAME air_arm_index COMMAND test_arm_index)
  add_executable(test_switch tests/test_switch.c)
  target_link_libraries(test_switch PRIVATE AIR::air)
  add_test(NAME air_switch COMMAND test_switch)
  add_executable(test_air_loop tests/test_air_loop.c)
  target_link_libraries(test_air_loop PRIVATE AIR::air)
  add_test(NAME air_loop COMMAND test_air_loop)
  add_executable(test_air_vectorize tests/test_air_vectorize.c)
  target_link_libraries(test_air_vectorize PRIVATE AIR::air)
  add_test(NAME air_vectorize COMMAND test_air_vectorize)
  add_executable(test_narrow tests/test_narrow.c)
  target_link_libraries(test_narrow PRIVATE AIR::air)
  add_test(NAME air_narrow COMMAND test_narrow)
  find_package(Threads QUIET)
  add_executable(test_air_pgo tests/test_air_pgo.c)
  target_link_libraries(test_air_pgo PRIVATE AIR::air $<$<BOOL:${Threads_FOUND}>:Threads::Threads>)
  add_test(NAME air_pgo COMMAND test_air_pgo)
  add_executable(test_air_pgo_session tests/test_air_pgo_session.c)
  target_link_libraries(test_air_pgo_session PRIVATE AIR::air)
  add_test(NAME air_pgo_session COMMAND test_air_pgo_session)
  add_executable(test_air_sched tests/test_air_sched.c)
  target_link_libraries(test_air_sched PRIVATE AIR::air)
  add_test(NAME air_sched COMMAND test_air_sched)
  add_executable(test_air_sched_fuzz tests/test_air_sched_fuzz.c)
  target_link_libraries(test_air_sched_fuzz PRIVATE AIR::air)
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
  target_link_libraries(test_air_tco PRIVATE AIR::air)
  add_test(NAME air_tco COMMAND test_air_tco)
  add_executable(test_air_tier tests/test_air_tier.c)
  target_link_libraries(test_air_tier PRIVATE AIR::air $<$<BOOL:${Threads_FOUND}>:Threads::Threads>)
  add_test(NAME air_tier COMMAND test_air_tier)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND Threads_FOUND
     AND NOT CMAKE_CROSSCOMPILING)
    add_executable(test_air_mc_tier_pgo tests/mc/mc_air_tier_pgo.c)
    target_link_libraries(test_air_mc_tier_pgo PRIVATE AIR::air Threads::Threads)
    add_test(NAME air_mc_tier_pgo COMMAND test_air_mc_tier_pgo)
    set_tests_properties(air_mc_tier_pgo PROPERTIES LABELS "model-check" TIMEOUT 60)
  endif()
  add_executable(test_risc_asm_pins tests/test_risc_asm_pins.c)
  target_link_libraries(test_risc_asm_pins PRIVATE AIR::air)
  add_test(NAME air_risc_asm_pins COMMAND test_risc_asm_pins)
  add_executable(test_s390x tests/test_s390x.c)
  target_link_libraries(test_s390x PRIVATE AIR::air)
  add_test(NAME air_s390x COMMAND test_s390x)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING
     AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    add_executable(test_x64_field_address tests/test_x64_field_address.c)
    target_link_libraries(test_x64_field_address PRIVATE AIR::air)
    add_test(NAME air_x64_field_address COMMAND test_x64_field_address)
    add_executable(test_x64_call_home tests/test_x64_call_home.c)
    target_link_libraries(test_x64_call_home PRIVATE AIR::air)
    add_test(NAME air_x64_call_home COMMAND test_x64_call_home)
    add_executable(test_x64_icall_pinned tests/test_x64_icall_pinned.c)
    target_link_libraries(test_x64_icall_pinned PRIVATE AIR::air)
    add_test(NAME air_x64_icall_pinned COMMAND test_x64_icall_pinned)
    add_executable(test_x64_win64_stkprobe tests/test_x64_win64_stkprobe.c)
    target_link_libraries(test_x64_win64_stkprobe PRIVATE AIR::air)
    add_test(NAME air_x64_win64_stkprobe COMMAND test_x64_win64_stkprobe)
    add_executable(test_f32 tests/test_f32.c)
    target_link_libraries(test_f32 PRIVATE AIR::air)
    add_test(NAME air_f32 COMMAND test_f32)
  endif()

  if(AIR_BUILD_TOOLS)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    find_program(AIR_JAVA java)
    find_program(AIR_JAVAC javac)
    find_program(AIR_JAVAP javap)
    if(Python3_Interpreter_FOUND AND AIR_JAVA AND AIR_JAVAC AND AIR_JAVAP AND NOT CMAKE_CROSSCOMPILING)
      add_test(NAME air_jvm COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm.py" "$<TARGET_FILE:airc>"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}" --javap "${AIR_JAVAP}")
      add_executable(air_emit_jvm_module tests/emit_jvm_module.c)
      target_link_libraries(air_emit_jvm_module PRIVATE AIR::air)
      add_test(NAME air_jvm_module COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_module.py" "$<TARGET_FILE:air_emit_jvm_module>"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}" --javap "${AIR_JAVAP}")
      add_executable(air_emit_jvm_exceptions tests/emit_jvm_exceptions.c)
      target_link_libraries(air_emit_jvm_exceptions PRIVATE AIR::air)
      add_test(NAME air_jvm_exceptions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_exceptions.py" "$<TARGET_FILE:air_emit_jvm_exceptions>"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_executable(air_emit_jvm_managed_module tests/emit_jvm_managed_module.c)
      target_link_libraries(air_emit_jvm_managed_module PRIVATE AIR::air)
      add_test(NAME air_jvm_managed_module COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_managed_module.py" "$<TARGET_FILE:air_emit_jvm_managed_module>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java22/air/runtime/NativeCalls.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}" --javap "${AIR_JAVAP}" --cc "${CMAKE_C_COMPILER}")
      set_tests_properties(air_jvm_managed_module PROPERTIES SKIP_RETURN_CODE 77)
      add_executable(air_emit_jvm_initializers tests/emit_jvm_initializers.c)
      target_link_libraries(air_emit_jvm_initializers PRIVATE AIR::air)
      add_test(NAME air_jvm_initializers COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_initializers.py" "$<TARGET_FILE:air_emit_jvm_initializers>"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_executable(air_emit_jvm_packed_args tests/emit_jvm_packed_args.c)
      target_link_libraries(air_emit_jvm_packed_args PRIVATE AIR::air)
      add_test(NAME air_jvm_packed_args COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_packed_args.py" "$<TARGET_FILE:air_emit_jvm_packed_args>"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_executable(air_emit_jvm_imports tests/emit_jvm_imports.c)
      target_link_libraries(air_emit_jvm_imports PRIVATE AIR::air)
      add_test(NAME air_jvm_imports COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_imports.py" "$<TARGET_FILE:air_emit_jvm_imports>"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}" --javap "${AIR_JAVAP}")
      add_executable(air_emit_jvm_address_providers tests/emit_jvm_address_providers.c)
      target_link_libraries(air_emit_jvm_address_providers PRIVATE AIR::air)
      add_test(NAME air_jvm_address_providers COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_address_providers.py" "$<TARGET_FILE:air_emit_jvm_address_providers>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/NativeMemory.java"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/StaticData.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}" --javap "${AIR_JAVAP}")
      add_executable(air_emit_jvm_blobs tests/emit_jvm_blobs.c)
      target_link_libraries(air_emit_jvm_blobs PRIVATE AIR::air)
      add_test(NAME air_jvm_blobs COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_blobs.py" "$<TARGET_FILE:air_emit_jvm_blobs>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/NativeMemory.java"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/StaticData.java"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/ModuleBlobs.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
    endif()
    if(Python3_Interpreter_FOUND AND AIR_JAVA AND AIR_JAVAC AND NOT CMAKE_CROSSCOMPILING)
      add_test(NAME air_jvm_word_class COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_word_class.py"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      set_tests_properties(air_jvm_word_class PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_jvm_unsafe COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_unsafe.py" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/NativeMemory.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_test(NAME air_jvm_context COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_context.py" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/TaskContext.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_test(NAME air_jvm_static_data COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_static_data.py" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/NativeMemory.java"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/StaticData.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_test(NAME air_jvm_frame COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_frame.py" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/NativeMemory.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
      add_test(NAME air_jvm_bitop COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_jvm_bitop.py" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/air/runtime/NativeMemory.java"
        --java "${AIR_JAVA}" --javac "${AIR_JAVAC}")
    endif()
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
        set_tests_properties(air_${target}_loops PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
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
      set_tests_properties(air_wasm64 PROPERTIES SKIP_RETURN_CODE 77)
      add_executable(emit_wasm_poll tests/emit_wasm_poll.c)
      target_link_libraries(emit_wasm_poll PRIVATE AIR::air)
      add_test(NAME air_wasm64_aux COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm_aux.mjs" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air" "$<TARGET_FILE:emit_wasm_poll>")
      set_tests_properties(air_wasm64_aux PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME air_wasm32 COMMAND "${AIR_NODE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasm64.mjs" "$<TARGET_FILE:airc>"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/sum.air" wasm32)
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
  set(AIR_TESTS air_cfg air_inline air_sort air_sort_merge air_ssa risc_offsets risc_frame_vars)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
      list(APPEND AIR_TESTS arm64_isel)
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
      list(APPEND AIR_TESTS rv64_ssa_pool)
    endif()
  endif()
  foreach(name IN LISTS AIR_TESTS)
    add_executable(test_${name} tests/test_${name}.c)
    target_link_libraries(test_${name} PRIVATE AIR::headers)
    add_test(NAME ${name} COMMAND test_${name})
  endforeach()
  add_executable(test_air_local tests/test_air_local.c)
  target_link_libraries(test_air_local PRIVATE AIR::air)
  add_test(NAME air_local COMMAND test_air_local)
endif()
