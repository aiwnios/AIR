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

add_library(air STATIC src/air.c src/sched.c src/x64_sysv.c src/x64_win64.c src/risc.c src/s390x.c src/text.c src/wasm.c src/jvm.c)
if(AIR_ENABLE_E2K_BACKEND)
  include(cmake/E2kBackend.cmake)
  air_attach_e2k_backend(air)
endif()
target_link_libraries(air PUBLIC AIR::headers)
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
  add_executable(test_air_pgo tests/test_air_pgo.c)
  target_link_libraries(test_air_pgo PRIVATE AIR::air)
  add_test(NAME air_pgo COMMAND test_air_pgo)
  add_executable(test_air_sched tests/test_air_sched.c)
  target_link_libraries(test_air_sched PRIVATE AIR::air)
  add_test(NAME air_sched COMMAND test_air_sched)
  add_executable(test_air_tco tests/test_air_tco.c)
  target_link_libraries(test_air_tco PRIVATE AIR::air)
  add_test(NAME air_tco COMMAND test_air_tco)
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
  set(AIR_TESTS air_cfg air_inline air_local air_ssa risc_offsets)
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
endif()
