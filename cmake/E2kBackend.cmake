# Shared by standalone AIR and by embedders building the C sources into their
# own target. No native gateway is needed to emit e2k code on another host.
set(_AIR_E2K_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../src")
function(air_attach_e2k_backend target)
  target_sources(${target} PRIVATE
    "${_AIR_E2K_SOURCE_DIR}/e2k.c"
    "${_AIR_E2K_SOURCE_DIR}/e2k_alloc.c"
    "${_AIR_E2K_SOURCE_DIR}/e2k_encode.c"
    "${_AIR_E2K_SOURCE_DIR}/e2k_sched.c")
  target_compile_definitions(${target} PRIVATE AIR_ENABLE_E2K_BACKEND=1)
endfunction()
