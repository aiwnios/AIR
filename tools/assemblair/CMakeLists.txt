cmake_minimum_required(VERSION 3.16)
project(assemblair LANGUAGES C)
option(AIR_EXPERIMENTAL_RV64_OPCODE_TABLE "Use generated RV64 opcode rows" ON)
if(NOT AIR_EXPERIMENTAL_RV64_OPCODE_TABLE)
  add_compile_definitions(AIR_EXPERIMENTAL_RV64_OPCODE_TABLE=0)
endif()
option(ASSEMBLAIR_S390X_GENERATED_TABLE "Use generated s390x instruction descriptors" ON)
if(NOT ASSEMBLAIR_S390X_GENERATED_TABLE)
  add_compile_definitions(ASSEMBLAIR_S390X_GENERATED_TABLE=0)
  set(s390x_table_test_mode fallback)
else()
  set(s390x_table_test_mode generated)
endif()
include(AssemblairSources.cmake)
add_executable(assemblair main.c elf_emit.c contract.c ${ASSEMBLAIR_INLINE_SOURCES}
  ias.c ias_elf.c ias_x64.c ias_cfi.c ias_dwarf.c)
target_include_directories(assemblair PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
target_compile_features(assemblair PRIVATE c_std_11)
install(TARGETS assemblair RUNTIME DESTINATION bin)
if(AIR_EXPERIMENTAL_RV64_OPCODE_TABLE)
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../../specs/riscv-opcodes/LICENSE"
    DESTINATION share/licenses/assemblair RENAME RISCV-OPCODES-LICENSE)
endif()
include(CTest)
if(BUILD_TESTING)
  add_test(NAME asm_x64_holyc COMMAND assemblair holyc "MOV RAX,[RDI+RSI*8]")
  set_tests_properties(asm_x64_holyc PROPERTIES PASS_REGULAR_EXPRESSION "488b04f7")
  add_test(NAME asm_x64_att COMMAND assemblair att "movq (%rdi,%rsi,8),%rax")
  set_tests_properties(asm_x64_att PROPERTIES PASS_REGULAR_EXPRESSION "488b04f7")
  add_test(NAME asm_x64_fixup COMMAND assemblair att "call helper@PLT+7")
  set_tests_properties(asm_x64_fixup PROPERTIES PASS_REGULAR_EXPRESSION "plt32 offset=1 symbol=helper addend=3")
  add_test(NAME asm_x64_reject COMMAND assemblair holyc "MOV [RAX],[RDX]")
  set_tests_properties(asm_x64_reject PROPERTIES WILL_FAIL TRUE)
  add_executable(test_fixup_hooks test_fixup_hooks.c target_fixup.c assemblair.c x64_encode.c target_aarch64.c target_rv64.c target_s390x.c target_e2k.c ../../src/e2k_encode.c)
  target_compile_features(test_fixup_hooks PRIVATE c_std_11)
  add_test(NAME asm_fixup_hooks COMMAND test_fixup_hooks)
  add_executable(test_ias_stream test_ias_stream.c ias.c ias_cfi.c ias_dwarf.c
    ias_elf.c ias_x64.c x64_encode.c target_aarch64.c target_rv64.c)
  target_compile_features(test_ias_stream PRIVATE c_std_11)
  add_test(NAME asm_ias_stream COMMAND test_ias_stream)
  add_executable(test_elf_unit test_elf_unit.c elf_emit.c ias_elf.c)
  target_compile_features(test_elf_unit PRIVATE c_std_11)
  add_test(NAME asm_elf_unit COMMAND test_elf_unit)
  if(NOT CMAKE_CROSSCOMPILING)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        find_program(ASSEMBLAIR_TEST_AS as)
        find_program(ASSEMBLAIR_TEST_OBJCOPY objcopy)
        find_program(ASSEMBLAIR_TEST_OBJDUMP objdump)
        if(ASSEMBLAIR_TEST_AS AND ASSEMBLAIR_TEST_OBJCOPY AND ASSEMBLAIR_TEST_OBJDUMP)
          add_test(NAME asm_x64_vex COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_avx.py" --assemblair "$<TARGET_FILE:assemblair>")
          set_tests_properties(asm_x64_vex PROPERTIES TIMEOUT 120)
          add_test(NAME asm_x64_evex COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_evex.py" --assemblair "$<TARGET_FILE:assemblair>")
          set_tests_properties(asm_x64_evex PROPERTIES TIMEOUT 120)
        endif()
      endif()
      add_test(NAME asm_rv64_opcode_snapshot
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../gen_rv64_opcodes.py" --check)
      add_test(NAME asm_rv64_generated_selection
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_rv64_selection.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_rv64_generated_selection PROPERTIES TIMEOUT 90)
      add_test(NAME asm_e2k_target
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_e2k.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_e2k_target PROPERTIES TIMEOUT 120)
      add_test(NAME asm_e2k_source_table
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/gen_e2k_source_table.py" --check)
      add_test(NAME asm_aarch64_alu_table
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_aarch64_alu_table.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_aarch64_alu_table PROPERTIES TIMEOUT 120)
      add_test(NAME asm_aarch64_control_table
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_aarch64_control_table.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_aarch64_control_table PROPERTIES TIMEOUT 120)
      add_test(NAME asm_risc_targets
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_targets.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_risc_targets PROPERTIES TIMEOUT 120)
      add_test(NAME asm_s390x_source
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_s390x.py" "$<TARGET_FILE:assemblair>" "${s390x_table_test_mode}")
      set_tests_properties(asm_s390x_source PROPERTIES TIMEOUT 120)
      add_test(NAME asm_s390x_generated_table
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/gen_s390x_table.py" --check)
      add_test(NAME asm_source_files
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_source.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_source_files PROPERTIES TIMEOUT 120)
      add_test(NAME asm_elf_objects
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_elf.py" "$<TARGET_FILE:assemblair>")
      set_tests_properties(asm_elf_objects PROPERTIES TIMEOUT 120)
      add_test(NAME asm_unified_parity
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/unified_parity.py"
          --assemblair "$<TARGET_FILE:assemblair>" --cc "${CMAKE_C_COMPILER}")
      set_tests_properties(asm_unified_parity PROPERTIES TIMEOUT 120)
      if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        find_program(ASSEMBLAIR_X64_TEST_AS as)
        find_program(ASSEMBLAIR_X64_TEST_OBJCOPY objcopy)
        if(ASSEMBLAIR_X64_TEST_AS AND ASSEMBLAIR_X64_TEST_OBJCOPY)
          add_test(NAME asm_x64_generated_vectors COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_generated_vectors.py"
            --assemblair "$<TARGET_FILE:assemblair>"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_generated_vectors PROPERTIES TIMEOUT 90)
          add_test(NAME asm_x64_segments COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_segments.py" --assemblair "$<TARGET_FILE:assemblair>")
          set_tests_properties(asm_x64_segments PROPERTIES TIMEOUT 120)
          add_test(NAME asm_x64_intrinsic_literals COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/header_census.py" --check --assemblair "$<TARGET_FILE:assemblair>")
          set_tests_properties(asm_x64_intrinsic_literals PROPERTIES TIMEOUT 120)
          add_test(NAME asm_x64_mask_registers COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_mask_registers.py" --assemblair "$<TARGET_FILE:assemblair>")
          add_test(NAME asm_ias_target_dispatch COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/c23/ias/target_dispatch.py")
          add_test(NAME asm_x64_evex_writemask COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_evex_writemask.py"
            --assemblair "$<TARGET_FILE:assemblair>"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_evex_writemask PROPERTIES TIMEOUT 90)
          add_test(NAME asm_x64_evex_broadcast COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_evex_broadcast.py"
            --assemblair "$<TARGET_FILE:assemblair>"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_evex_broadcast PROPERTIES TIMEOUT 90)
          add_test(NAME asm_x64_evex_vl COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_evex_vl.py"
            --assemblair "$<TARGET_FILE:assemblair>"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_evex_vl PROPERTIES TIMEOUT 90)
          add_test(NAME asm_x64_evex_transfers COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_evex_transfers.py"
            --assemblair "$<TARGET_FILE:assemblair>"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_evex_transfers PROPERTIES TIMEOUT 90)
          add_test(NAME asm_x64_evex_scalar COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_evex_scalar.py"
            --assemblair "$<TARGET_FILE:assemblair>" --cc "${CMAKE_C_COMPILER}"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_evex_scalar PROPERTIES TIMEOUT 90)
          add_test(NAME asm_x64_scalar_moves COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_scalar_moves.py"
            --assemblair "$<TARGET_FILE:assemblair>" --cc "${CMAKE_C_COMPILER}"
            --as "${ASSEMBLAIR_X64_TEST_AS}" --objcopy "${ASSEMBLAIR_X64_TEST_OBJCOPY}")
          set_tests_properties(asm_x64_scalar_moves PROPERTIES TIMEOUT 90)
        endif()
      endif()
      if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        add_test(NAME asm_x64_vex_mixed COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_vex_mixed.py"
          --assemblair "$<TARGET_FILE:assemblair>" --cc "${CMAKE_C_COMPILER}")
        set_tests_properties(asm_x64_vex_mixed PROPERTIES TIMEOUT 90)
      endif()
      set(mixed_import_check "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/check_xed_vex_mixed_import.py")
      if(EXISTS "${mixed_import_check}")
        add_test(NAME asm_x64_vex_mixed_import COMMAND "${Python3_EXECUTABLE}" -B "${mixed_import_check}")
      endif()
      if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        add_test(NAME asm_x64_fma3 COMMAND "${Python3_EXECUTABLE}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/test_x64_fma3.py"
          --assemblair "$<TARGET_FILE:assemblair>" --cc "${CMAKE_C_COMPILER}")
        set_tests_properties(asm_x64_fma3 PROPERTIES TIMEOUT 90)
      endif()
      set(fma_import_check "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/check_xed_fma3_import.py")
      if(EXISTS "${fma_import_check}")
        add_test(NAME asm_x64_fma3_import COMMAND "${Python3_EXECUTABLE}" -B "${fma_import_check}")
      endif()
      set(vex_check "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/check_x64_vex.py")
      if(EXISTS "${vex_check}")
        add_test(NAME asm_x64_vex_table COMMAND "${Python3_EXECUTABLE}" "${vex_check}")
      endif()
    endif()
  endif()
endif()
