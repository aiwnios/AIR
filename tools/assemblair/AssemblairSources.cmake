# Shared inline/source image emitter for Assemblair CLI and HolyC host.
# The callers supply their own x64 encoder and CLI/host adapters.
set(ASSEMBLAIR_INLINE_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/assemblair.c"
  "${CMAKE_CURRENT_LIST_DIR}/effects.c"
  "${CMAKE_CURRENT_LIST_DIR}/inline_asm.c"
  "${CMAKE_CURRENT_LIST_DIR}/source.c"
  "${CMAKE_CURRENT_LIST_DIR}/target_fixup.c"
  "${CMAKE_CURRENT_LIST_DIR}/target_aarch64.c"
  "${CMAKE_CURRENT_LIST_DIR}/target_rv64.c"
  "${CMAKE_CURRENT_LIST_DIR}/target_s390x.c"
  "${CMAKE_CURRENT_LIST_DIR}/target_e2k.c"
  "${CMAKE_CURRENT_LIST_DIR}/../../src/e2k_encode.c")
