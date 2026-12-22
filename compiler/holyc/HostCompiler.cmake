# Host bootstrap frontend and HolyC -> AIR adapter. The self-hosted
# boot sources are still staged separately from this C compiler.
set(AIWN_HOLYC_COMPILER_ROOT "${CMAKE_CURRENT_LIST_DIR}")
set(AIWN_HOLYC_FRONTEND_SOURCES
  "${AIWN_HOLYC_COMPILER_ROOT}/frontend/cir.c"
  "${AIWN_HOLYC_COMPILER_ROOT}/frontend/direct_handoff.c"
  "${AIWN_HOLYC_COMPILER_ROOT}/frontend/lex.c"
  "${AIWN_HOLYC_COMPILER_ROOT}/frontend/optpass.c"
  "${AIWN_HOLYC_COMPILER_ROOT}/frontend/parser.c"
)
set(AIWN_HOLYC_LEX_SOURCE "${AIWN_HOLYC_COMPILER_ROOT}/frontend/lex_operators.c")
set(AIWN_HOLYC_BACKEND_SOURCE "${AIWN_HOLYC_COMPILER_ROOT}/backend/backend.c")
