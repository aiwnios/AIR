include_guard(GLOBAL)

# AIRRules has exactly one source (src/rules/optimizer.airrule) and one
# generator (tools/gen_optimizer_rules.py). A consumer sees its C either from
# the build tree or from the checked-in bootstrap snapshot in
# include/air/bootstrap. This option selects the snapshot explicitly, so the C
# bootstrap can be built and exercised even on a host that has Python. Without
# Python the snapshot is selected automatically. Installed headers always use
# the snapshot because no generator ships with them.
option(AIR_REWRITE_BOOTSTRAP_RULES
  "Consume the checked-in AIRRules bootstrap snapshot instead of generating C" OFF)

# Both standalone AIR and Aiwnios's embedded AIR sources use this adapter.
# If both are present in one build tree, share one generation action.
function(air_add_optimizer_rule_adapter air_source)
  if(TARGET air_optimizer_rule_adapter)
    return()
  endif()
  add_library(air_optimizer_rule_adapter INTERFACE)
  if(AIR_REWRITE_BOOTSTRAP_RULES)
    message(STATUS "AIR optimizer rules: using the checked-in bootstrap snapshot")
    return()
  endif()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(NOT Python3_Interpreter_FOUND)
    message(STATUS "Python3 unavailable; using AIR optimizer-rule bootstrap snapshots")
    return()
  endif()

  set(source "${air_source}/src/rules/optimizer.airrule")
  set(generator "${air_source}/tools/gen_optimizer_rules.py")
  set(unsigned_packet "${air_source}/src/rules/drafts/x64-registers.airrule")
  set(signed_packet "${air_source}/src/rules/drafts/x64-register-cohort.airrule")
  set(frame_reload "${air_source}/src/rules/drafts/private-frame-load-reuse.airrule")
  set(include_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
  set(output "${include_dir}/air/rules")
  set(files "${output}/rewrite_expr.inc" "${output}/rewrite_cfg.h" "${output}/rewrite_cfg_optin.h" "${output}/rewrite_cir_copy.h" "${output}/rewrite_cir_return.h"
    "${output}/rewrite_cir_popcount.h" "${output}/rewrite_target.h" "${output}/rewrite_stats.h"
    "${output}/rewrite_x64_div_roles.h" "${output}/rewrite_frame_reload.h")
  add_custom_command(OUTPUT ${files}
    COMMAND "${Python3_EXECUTABLE}" "${generator}" "${source}" "${output}"
      --x64-div-packets "${unsigned_packet}" "${signed_packet}"
      --frame-reload-draft "${frame_reload}"
    DEPENDS "${generator}" "${source}" "${unsigned_packet}" "${signed_packet}" "${frame_reload}"
    COMMENT "Compiling AIR optimizer rules to C adapters" VERBATIM)
  add_custom_target(air_generate_rewrite_rules DEPENDS ${files})
  add_dependencies(air_optimizer_rule_adapter air_generate_rewrite_rules)
  target_include_directories(air_optimizer_rule_adapter INTERFACE "${include_dir}")
  target_compile_definitions(air_optimizer_rule_adapter INTERFACE AIR_USE_GENERATED_REWRITE_RULES=1)
  set_target_properties(air_optimizer_rule_adapter PROPERTIES
    AIR_RULE_PYTHON "${Python3_EXECUTABLE}" AIR_RULE_OUTPUT "${output}")
endfunction()
