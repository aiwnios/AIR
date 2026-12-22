/* Per-rule matcher counters for generated AIRRules adapters.
 * Off unless AIR_RULES_STATS is defined to 1. Counters are TU-local
 * because the generated matchers are inline in headers. */
#pragma once

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#  include <air/rules/rewrite_stats.h>
#else
#  include "bootstrap/rewrite_stats.h"
#endif
