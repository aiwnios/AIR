if(CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
   OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  message(FATAL_ERROR "The C23 AIR compiler currently targets native Linux x86-64 SysV")
endif()
if(AIR_BUILD_TESTS)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
endif()
set(AIRC23_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tools/c23/frontend")
add_executable(airc23-fe
  "${AIRC23_SRC}/main.c" "${AIRC23_SRC}/common.c"
  "${AIRC23_SRC}/attributes.c" "${AIRC23_SRC}/lex.c" "${AIRC23_SRC}/pp.c" "${AIRC23_SRC}/types.c"
  "${AIRC23_SRC}/expr.c" "${AIRC23_SRC}/parser.c"
  "${AIRC23_SRC}/cir.c" "${AIRC23_SRC}/cir_data.c" "${AIRC23_SRC}/cir_lto.c" "${AIRC23_SRC}/cir_full_lto.c" "${AIRC23_SRC}/cir_full_artifact.c"
  "${AIRC23_SRC}/static_image.c" "${AIRC23_SRC}/emit_cir.c"
  "${AIRC23_SRC}/cir_x87.c" "${AIRC23_SRC}/cir_air.c" "${AIRC23_SRC}/asm_air.c" "${AIRC23_SRC}/asm_registers.c")
target_sources(airc23-fe PRIVATE "${AIRC23_SRC}/cir_llvm.c" "${AIRC23_SRC}/cir_llvm_globals.c")
target_compile_features(airc23-fe PRIVATE c_std_11)
target_link_libraries(airc23-fe PRIVATE AIR::air m)
file(RELATIVE_PATH AIRCC_RELDATA "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBEXECDIR}/air-c23")
add_executable(aircc tools/c23/native_driver.c tools/c23/thin_index.c tools/c23/native_lto_elf.c)
target_compile_features(aircc PRIVATE c_std_11)
target_compile_definitions(aircc PRIVATE "AIRCC_LIBEXEC_REL=\"${AIRCC_RELDATA}\"")
add_custom_target(aircc_headers
  COMMAND "${CMAKE_COMMAND}" -E copy_directory "${AIRC23_SRC}/include" "${CMAKE_CURRENT_BINARY_DIR}/air-c23-include")
add_dependencies(aircc airc23-fe aircc_headers)
install(TARGETS aircc RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(TARGETS airc23-fe RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23")
install(DIRECTORY "${AIRC23_SRC}/include" DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/air-c23")
