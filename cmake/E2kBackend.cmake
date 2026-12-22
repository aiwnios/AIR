# Shared by standalone AIR and by embedders building the C sources into their
# own target. No native gateway is needed to emit e2k code on another host.
set(_AIR_E2K_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../src")
# This option changes only an already enabled E2K backend. It does not
# turn on E2K for any standalone or embedding build.
option(AIR_EXPERIMENTAL_E2K_VOLATILE "Preserve scalar volatile memory effects in native E2K AIR" ON)
option(AIR_E2K_PROFILE "Count bridge calls and nested native entry depths" OFF)
option(AIR_E2K_LINK_BYPASS "Enable experimental E2K guest link bypass" OFF)
option(AIR_EXPERIMENTAL_E2K_SSA "Build bounded experimental E2K frame SSA" OFF)
option(AIR_EXPERIMENTAL_E2K_UNROLL "Compile the opt-in counted-loop unroller" OFF)
option(AIR_EXPERIMENTAL_E2K_PACKED "Compile E8C2 packed and hard-factor loop controls" OFF)
if(AIR_EXPERIMENTAL_E2K_PACKED AND NOT AIR_EXPERIMENTAL_E2K_UNROLL)
  message(FATAL_ERROR "The packed loop controls require AIR_EXPERIMENTAL_E2K_UNROLL=ON")
endif()

# Runtime, emitter, and assembler agree on the guest register and frame ABI.
function(air_apply_e2k_options target)
  # AirFunction and AirE2kStats cross the library/embedding boundary.
  if(AIR_EXPERIMENTAL_E2K_SSA)
    target_compile_definitions(${target} PUBLIC AIR_EXPERIMENTAL_E2K_SSA=1)
  endif()
  if(AIR_EXPERIMENTAL_E2K_UNROLL)
    target_compile_definitions(${target} PUBLIC AIR_EXPERIMENTAL_E2K_UNROLL=1)
  endif()
  if(AIR_EXPERIMENTAL_E2K_PACKED)
    target_compile_definitions(${target} PUBLIC AIR_EXPERIMENTAL_E2K_PACKED=1)
  endif()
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
  target_compile_definitions(${target} PRIVATE AIR_ENABLE_E2K_BACKEND=1
    AIR_EXPERIMENTAL_E2K_VOLATILE=$<BOOL:${AIR_EXPERIMENTAL_E2K_VOLATILE}>)
  air_apply_e2k_options(${target})
endfunction()
