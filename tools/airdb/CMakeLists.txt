if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  cmake_minimum_required(VERSION 3.16)
  project(airdb LANGUAGES C)
endif()
if(AIWN_EXPERIMENTAL_AIRDB_RUN AND NOT TARGET backend_c)
  message(FATAL_ERROR "Build launched-child airdb from the Aiwnios root; standalone airdb is offline only")
endif()

# The AIR parent build already declares this option; only a standalone
# airdb configure needs to create it.
if(NOT DEFINED AIR_ENABLE_REFLECTION)
  option(AIR_ENABLE_REFLECTION "Build the optional reflection registry and SDK" OFF)
endif()
# The AIR parent build governs CTest registration with AIR_BUILD_TESTS.
# Standalone airdb and Aiwnios do not define it, so keep their behavior.
if(DEFINED AIR_BUILD_TESTS)
  set(AIRDB_REGISTER_TESTS ${AIR_BUILD_TESTS})
else()
  set(AIRDB_REGISTER_TESTS ON)
endif()
add_executable(airdb main.c hcrt.c hcrt_archive.c elf_debug.c dwarf_unwind.c)
if(AIR_ENABLE_REFLECTION)
  target_sources(airdb PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../src/reflect.c")
  target_include_directories(airdb PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../reflection/include")
  target_compile_definitions(airdb PRIVATE AIR_ENABLE_REFLECTION=1)
endif()
set_target_properties(airdb PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
# The shared reflection description lives beside the AIR headers. The root
# build may point AIWN_AIR_DIR at an override; standalone airdb uses the
# in-tree headers.
if(DEFINED AIWN_AIR_INCLUDE_DIR)
  target_include_directories(airdb PRIVATE "${AIWN_AIR_INCLUDE_DIR}")
else()
  target_include_directories(airdb PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
endif()
if(MINGW)
  target_link_options(airdb PRIVATE -municode)
endif()

# Optional zlib lets the offline reader decode SHF_COMPRESSED and legacy
# .zdebug_* sections instead of rejecting them; without it airdb reports
# clearly that compressed debug info needs zlib.
find_package(ZLIB QUIET)
if(ZLIB_FOUND)
  target_link_libraries(airdb PRIVATE ZLIB::ZLIB)
  target_compile_definitions(airdb PRIVATE AIRDB_HAVE_ZLIB=1)
endif()
# Optional zstd for ELFCOMPRESS_ZSTD sections (GCC -gz=zstd).
find_path(AIRDB_ZSTD_INCLUDE_DIR zstd.h)
find_library(AIRDB_ZSTD_LIBRARY zstd)
if(AIRDB_ZSTD_INCLUDE_DIR AND AIRDB_ZSTD_LIBRARY)
  target_include_directories(airdb PRIVATE "${AIRDB_ZSTD_INCLUDE_DIR}")
  target_link_libraries(airdb PRIVATE "${AIRDB_ZSTD_LIBRARY}")
  target_compile_definitions(airdb PRIVATE AIRDB_HAVE_ZSTD=1)
endif()

if(AIWN_EXPERIMENTAL_AIRDB_RUN)
  target_compile_definitions(airdb PRIVATE AIWN_EXPERIMENTAL_AIRDB_RUN=1)
  target_sources(airdb PRIVATE live_process.c live_symbols.c live_run.c)
  if(AIR_ENABLE_REFLECTION)
    add_executable(test_airdb_holyc_sidecar test_holyc_sidecar.c "${CMAKE_CURRENT_SOURCE_DIR}/../../src/reflect.c")
    target_include_directories(test_airdb_holyc_sidecar PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../../include" "${CMAKE_CURRENT_SOURCE_DIR}/../../reflection/include")
    target_compile_definitions(test_airdb_holyc_sidecar PRIVATE AIR_ENABLE_REFLECTION=1)
    set_target_properties(test_airdb_holyc_sidecar PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    if(AIRDB_REGISTER_TESTS)
      add_test(NAME air_airdb_holyc_sidecar COMMAND test_airdb_holyc_sidecar)
    endif()
  endif()
  add_executable(test_airdb_jit_map test_jit_debug_map.c)
  set_target_properties(test_airdb_jit_map PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
endif()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(AIRDB_REGISTER_TESTS AND Python3_Interpreter_FOUND)
  add_test(NAME air_airdb_repl COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/test_repl.py" --airdb "$<TARGET_FILE:airdb>")
  set_tests_properties(air_airdb_repl PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  add_test(NAME air_airdb_compressed COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/test_compressed.py" --airdb "$<TARGET_FILE:airdb>"
    --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_airdb_compressed PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  add_test(NAME air_airdb_locals COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/test_offline_locals.py" --airdb "$<TARGET_FILE:airdb>"
    --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_airdb_locals PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  add_test(NAME air_airdb_dwarf5_loclists COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/test_dwarf5_loclists.py" --cc "${CMAKE_C_COMPILER}")
  set_tests_properties(air_airdb_dwarf5_loclists PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

if(AIRDB_REGISTER_TESTS)
  add_executable(test_airdb_cfi test_dwarf_unwind.c dwarf_unwind.c)
  target_include_directories(test_airdb_cfi PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  add_test(NAME air_airdb_cfi COMMAND test_airdb_cfi)

  add_executable(test_airdb_elf_errors test_elf_errors.c elf_debug.c)
  target_include_directories(test_airdb_elf_errors PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
  set_target_properties(test_airdb_elf_errors PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  add_test(NAME air_airdb_elf_errors COMMAND test_airdb_elf_errors)
endif()
