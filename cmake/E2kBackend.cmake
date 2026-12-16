# Shared by standalone AIR and by embedders building the C sources into their
# own target. No native gateway is needed to emit e2k code on another host.
set(_AIR_E2K_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../src")
option(AIR_E2K_PROFILE "Count bridge calls and nested native entry depths" OFF)
option(AIR_E2K_LINK_BYPASS "Enable experimental E2K guest link bypass" OFF)

# Runtime, emitter, and assembler agree on the guest register and frame ABI.
function(air_apply_e2k_options target)
  foreach(flag IN ITEMS AIR_E2K_PROFILE AIR_E2K_LINK_BYPASS)
    if(${flag})
      target_compile_definitions(${target} PRIVATE "${flag}=1")
    endif()
  endforeach()
endfunction()

function(air_attach_e2k_backend target)
  target_sources(${target} PRIVATE
    "${_AIR_E2K_SOURCE_DIR}/e2k.c"
    "${_AIR_E2K_SOURCE_DIR}/e2k_alloc.c"
    "${_AIR_E2K_SOURCE_DIR}/e2k_encode.c"
    "${_AIR_E2K_SOURCE_DIR}/e2k_sched.c")
  target_compile_definitions(${target} PRIVATE AIR_ENABLE_E2K_BACKEND=1)
  air_apply_e2k_options(${target})
endfunction()
