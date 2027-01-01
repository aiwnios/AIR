/* ---- MCST Elbrus E2K machine model (E8C2 e2k-v5 / 2S3 e2k-v6 VLIW) ---- */
static const AirSchedOpCost sched_costs_e2k[AIR_OP_COUNT] = {
  [AIR_ARG] = {1, 1, 1, UNIT_ALU}, [AIR_IMM] = {1, 1, 1, UNIT_ALU},
  [AIR_COPY] = {1, 1, 1, UNIT_ALU}, [AIR_FRAME_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_DATA_ADDR] = {1, 1, 1, UNIT_ALU}, [AIR_SHORT_ADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_LADDR] = {1, 1, 1, UNIT_ALU},
  [AIR_ADD] = {1, 1, 1, UNIT_ALU}, [AIR_SUB] = {1, 1, 1, UNIT_ALU},
  [AIR_AND] = {1, 1, 1, UNIT_ALU}, [AIR_OR] = {1, 1, 1, UNIT_ALU},
  [AIR_XOR] = {1, 1, 1, UNIT_ALU}, [AIR_NEG] = {1, 1, 1, UNIT_ALU},
  [AIR_BNOT] = {1, 1, 1, UNIT_ALU}, [AIR_SEXT] = {1, 1, 1, UNIT_ALU},
  [AIR_ZEXT] = {1, 1, 1, UNIT_ALU}, [AIR_SHL] = {1, 1, 1, UNIT_ALU},
  [AIR_SHR] = {1, 1, 1, UNIT_ALU}, [AIR_SAR] = {1, 1, 1, UNIT_ALU},
  [AIR_ZERO] = {1, 1, 1, UNIT_ALU}, [AIR_ICMP] = {1, 1, 1, UNIT_ALU},
  [AIR_SELECT] = {1, 1, 1, UNIT_ALU}, /* merged / cmoved */
  [AIR_MUL] = {3, 2, 1, UNIT_ALU}, [AIR_UMULHI] = {4, 2, 1, UNIT_ALU},
  [AIR_SDIV] = {18, 24, 2, UNIT_ALU}, [AIR_UDIV] = {18, 24, 2, UNIT_ALU},
  [AIR_SMOD] = {20, 28, 3, UNIT_ALU}, [AIR_UMOD] = {20, 28, 3, UNIT_ALU},
  [AIR_LOAD] = {3, 2, 1, UNIT_MEM}, [AIR_STORE] = {1, 2, 1, UNIT_MEM},
  [AIR_VGET] = {3, 2, 1, UNIT_MEM}, [AIR_VSET] = {1, 2, 1, UNIT_MEM},
  [AIR_SEG_LOAD] = {3, 2, 1, UNIT_MEM}, [AIR_PREFETCH] = {1, 2, 1, UNIT_MEM},
  [AIR_ATOMIC_RMW] = {8, 16, 2, UNIT_MEM}, [AIR_ATOMIC_CAS] = {10, 20, 2,
    UNIT_MEM},
  [AIR_BITOP] = {5, 6, 2, UNIT_MEM}, [AIR_BOUNDS_CHECK] = {1, 1, 1, UNIT_ALU},
  [AIR_CALL] = {6, 4, 1, UNIT_ALU},
  [AIR_FADD] = {4, 2, 1, UNIT_FP}, [AIR_FSUB] = {4, 2, 1, UNIT_FP},
  [AIR_FMUL] = {4, 2, 1, UNIT_FP}, [AIR_FMA] = {4, 2, 1, UNIT_FP},
  [AIR_FDIV] = {16, 24, 1, UNIT_FP}, [AIR_FSQRT] = {18, 28, 1, UNIT_FP},
  [AIR_FNEG] = {1, 1, 1, UNIT_FP}, [AIR_FABS] = {1, 1, 1, UNIT_FP},
  [AIR_FCMP] = {3, 2, 1, UNIT_FP}, [AIR_I2F] = {4, 2, 1, UNIT_FP},
  [AIR_U2F] = {4, 2, 1, UNIT_FP}, [AIR_F2I] = {4, 2, 1, UNIT_FP},
  [AIR_F2U] = {4, 2, 1, UNIT_FP}, [AIR_FCONVERT] = {4, 2, 1, UNIT_FP},
  [AIR_BITCAST_I2F] = {1, 1, 1, UNIT_FP}, [AIR_BITCAST_F2I] = {1, 1, 1,
    UNIT_FP},


};

static const AirSchedOpCost sched_mode_e2k[AIR_MODE_COST_COUNT] = {
  [AIR_MODE_COST_MEMORY_COPY] = {5, 8, 3, UNIT_MEM},
  [AIR_MODE_COST_MEMORY_FILL] = {4, 8, 2,
    UNIT_MEM},
  [AIR_MODE_COST_MEMORY_COMPARE] = {6, 8, 3, UNIT_MEM},
};
