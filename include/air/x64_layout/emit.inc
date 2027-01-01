static int x64_generate_mode_impl(AirFunction *f, const AirAllocation *a,
                                  X64Layout *L, AirOffsets *off, X64Stream *s,
                                  int keep_value_offsets, X64GenScratch *sc) {
  int forward_calls = !AIR_X64_WIN64 && f->is_aot && f->ncalls
      && !keep_value_offsets &&
  L->holes && L->holes->residency && !L->abi.explicit_profile && L->tmp0 == 0 &&
  !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
  !f->x64_debug && !f->x64_cfi &&
  air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_ABI_TRANSFER);
  int combine_zext32 = !AIR_X64_WIN64 && f->is_aot && !keep_value_offsets &&
  air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_ZEXT32) &&
  !f->nasms && !f->npins && !f->has_setjmp && !f->x64_gnu_setjmp &&
  (!f->x64_debug
      || (L->holes && L->holes->residency)) && !f->x64_cfi
      && !L->abi.explicit_profile;
  /* Resolve the feature request once at generation entry, not during
   * individual paired emissions. Keep the expensive register proof lazy. */
  int pair_keep_x = (!AIR_X64_WIN64 && f->is_aot &&
                     (f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
                     air_function_pair_keep_x_enabled(f)) ? -2 : -1;
  X64FpPool fp_pool;
  fp_pool.count = fp_pool.refs = 0;
  L->remat_off = off;
  sc->rbp_cache.end = UINT_MAX;
  L->rbp_cache = L->opaque_asm ? NULL : &sc->rbp_cache;
  L->redir_val = UINT32_MAX;
  L->redir_reg = 0;
  if (keep_value_offsets && f->nv > off->vcap) {
    unsigned nc = f->nv < 256 ? 256 : f->nv * 2;
    free(off->value);
    off->value = (unsigned *)malloc(nc * sizeof *off->value);
    if (!off->value) return 0;
    off->vcap = nc;
  }
  if (f->nb > off->bcap) {
    unsigned nc = f->nb < 64 ? 64 : f->nb * 2;
    free(off->end);
    free(off->block);
    off->end = (unsigned *)malloc(nc * sizeof *off->end);
    off->block = (unsigned *)malloc(nc * sizeof *off->block);
    if (!off->end || !off->block) return 0;
    off->bcap = nc;
  }
  off->nblob_refs = 0;
  off->nladdr_refs = 0;
  s->len = 0;
  s->failed = 0;

  /* ---- Block layout ----
   * Default: PGO hot-trace ordering from measured block counts, identity
   * otherwise. AIR_X64_OPT_ICACHE_LAYOUT replaces that with the i-cache
   * planner (chains, cold sinking, loop-header alignment); off, nothing
   * below changes for non-AOT callers. For AOT -O2/-O3 functions where
   * icache layout is not active or declined (e.g. -O2, switches, computed
   * goto with closed ELF labels), fall back to the zero-padding guard/cold
   * layout so hot traces fall through and cold deopt blocks sink out of line. */
  int icache_on = (f->x64_opt_flags & AIR_X64_OPT_ICACHE_LAYOUT) != 0;
  unsigned *pgo_order = NULL;
  int source_order = 0;
  unsigned icache_bias = 0;
  int bucket = 0;
  int closed_labels_ok = 0;
  if (f->nasms && !L->opaque_asm) {
    sc->label_dest = (unsigned *)calloc(f->nb, sizeof *sc->label_dest);
    if (sc->label_dest && x64_collect_elf_labels(f, sc->label_dest)) {
      closed_labels_ok = 1;
    } else {
      free(sc->label_dest);
      sc->label_dest = NULL;
    }
  }
  if (f->is_aot && !keep_value_offsets && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (!f->x64_debug || (L->holes && L->holes->residency)) &&
      (!f->nasms || closed_labels_ok)) {
    sc->reach = x64_compute_reachable_blocks(f, sc->label_dest);
  }
  if (air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_BUCKET_LAYOUT)) {
    /* Independent typed producer witness. On accepted layout use the same
     * ownership and weight path as the existing icache planner. On veto keep
     * independently selected legacy/PGO/source-only behavior untouched. */
    unsigned align = f->x64_icache_entry_align;
    int eligible = !AIR_X64_WIN64 && !L->abi.explicit_profile && align
        && align <= 64 && !(align&(align-1));
    for (unsigned k=0;eligible&&k<f->nb;k++)
    if (f->block[k].exit==AIR_JNZ&&a->spill[f->block[k].result]==AIR_MASKED_BRANCH_FUSED)
    eligible = 0;
    if (eligible&&air_x64_bucket_plan_build(f,&sc->icache)) {
      bucket = 1;
      icache_on = 1;
      pgo_order = sc->icache.order;
    }
  }
  if (bucket) {
    /* No padding or old-policy retry after admission. */
  } else if (icache_on) {
    AirX64IcacheTuning t = x64_icache_tuning(f);
    unsigned align = t.align_plus1 ? t.align_plus1 - 1u : 6u;
    icache_bias = t.pad;
    clock_t plan_start = air_x64_phase_begin();
    if (air_x64_icache_plan_build_mode(f, align, &sc->icache, f->x64_opt_stats != NULL))
    pgo_order = sc->icache.order;
    air_x64_phase_end(plan_start, "icache-plan", NULL, f->nb, f->nv,
                      sc->icache.loop_headers, pgo_order != NULL);
  } else {
    pgo_order = x64_pgo_block_order(f);
    if (!pgo_order) {
      pgo_order = x64_source_block_order(f);
      source_order = pgo_order != NULL;
    }
    sc->owned_order = pgo_order;
  }
  if (!pgo_order && f->is_aot &&
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)) &&
      !keep_value_offsets && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (!f->x64_debug || (L->holes && L->holes->residency)) &&
      (!f->nasms || closed_labels_ok)) {
    if (air_x64_guard_layout_build(f, sc->label_dest, &sc->owned_order, &sc->guard_switch_end))
    pgo_order = sc->owned_order;
  }
  unsigned *sw_end_arr = sc->icache.switch_end
      ? sc->icache.switch_end : sc->guard_switch_end;
  if (pgo_order && f->x64_opt_stats) {
    for (unsigned i = 0; i < f->nb; i++)
    if (pgo_order[i]!=i) {
      if (source_order)f->x64_opt_stats->source_blocks_moved++;
      else f->x64_opt_stats->pgo_blocks_moved++;
    }
    if (icache_on && sc->icache.order) {
      f->x64_opt_stats->icache_fallthroughs = sc->icache.fallthroughs;
      f->x64_opt_stats->icache_fallthroughs_before =
          sc->icache.fallthroughs_before;
      f->x64_opt_stats->icache_line_cost = sc->icache.line_cost;
      f->x64_opt_stats->icache_line_cost_before = sc->icache.line_cost_before;
      f->x64_opt_stats->icache_btb = sc->icache.btb_conflicts;
      f->x64_opt_stats->icache_btb_before = sc->icache.btb_conflicts_before;
      f->x64_opt_stats->icache_btb_moves = sc->icache.btb_moves;
    }
  }
  /* The hottest aligned header is the only one that receives the
   * experimental phase bias. */
  unsigned icache_bias_block = UINT32_MAX;
  if (icache_on && sc->icache.align_log2 && sc->icache.weight) {
    double best = -1;
    for (unsigned k = 0; k < f->nb; k++)
    if (sc->icache.align_log2[k] && sc->icache.weight[k] > best) {
      best = sc->icache.weight[k];
      icache_bias_block = k;
    }
  }
  X64PgoFixup fix_stack[256];
  X64PgoFixup *pgo_fix = f->nb <= 128u
      ? fix_stack
  : (sc->heap_fix = (X64PgoFixup *)malloc((size_t)f->nb * 2u * sizeof *pgo_fix));
  unsigned pgo_nfix = 0;
  if (!pgo_fix) return 0;

  /* ---- Shrink-wrapping plan ---- */
  uint8_t sw_prefix[512];
  unsigned sw_slow_entry = UINT32_MAX;
  int sw_active = x64_plan_shrink_wrap(f, a, L, sw_prefix, &sw_slow_entry);

  x64_cfi_emit(f,L,SIZE_MAX,0,0);
  x64_debug_emit(f,L,SIZE_MAX,0);
  /* ---- Prologue ---- */
  if (!x64_ensure(s, 384 + 9 * (unsigned)__builtin_popcount(L->scalar_home_mask))) return 0;
  int pn_entry = 0;
  if (f->c_preserve_none == 2) {
    if (AIR_X64_WIN64 || f->argc > 6) return 0;
    pn_entry = x64_pn_entry(s, f, a, L);
    if (!pn_entry)
    for (unsigned j = f->argc; j-- > 0;)
    x64_mov(s, (unsigned)L->abi.int_args[j], (unsigned)x64_pn_args[j]);
  }
  if (!sw_active) {
    x64_emit_entry_fast_guard(s, f, L);
    x64_emit_prologue(s, f, L);
  }
#if !AIR_X64_WIN64
  /* Keep RBP at the actual entry frame so incoming arguments, return PC,
     and callee saves retain their ABI offsets. The outgoing region starts
     at the new RSP and can move downward by up to eight bytes, away from
     fixed locals and spills. Calls and dynamic allocations retain 16B
     alignment even when this function entered from an 8B-only caller. */
  if (!L->leaf_noframe&&f->x64_realign_rsp)x64_alu_imm32(s,4 /* and */,4,-16);
#endif
  /* Outgoing over-aligned MEMORY arguments (or an explicit ABI profile)
   * strengthen the call-site RSP promise, not our incoming alignment.
   * Keep the original RBP/CFA for incoming arguments, locals and unwind. */
  if (!L->leaf_noframe && L->out_align > 16)
  x64_alu_imm32(s, 4 /* and */, 4 /* rsp */, -(int32_t)L->out_align);
  for (unsigned bits = L->scalar_home_mask; bits; bits &= bits-1) {
    unsigned bit = (unsigned)__builtin_ctz(bits);
    int d = x64_scalar_home_disp(L, bit);
    if (bit < 16) x64_store_mem(s, 5 /* rbp */, d, bit, 8);
    else x64_movsd_store(s, 5 /* rbp */, d, bit-16);
  }
  for (int p = 0; p < f->npins; p++) {
    x64_store_mem(s, 5 /* rbp */, x64_pin_disp(L, p), (unsigned)f->pin_regs[p], 8);
  }
  for (int i = 0; i < L->n_saved_xmms; i++) {
    x64_movdqu_ldst(s, (unsigned)L->saved_xmm_list[i], 5 /* rbp */,
                    L->saved_xmm_base_disp + i * 16, 1 /* store */);
  }

#if !AIR_X64_WIN64
  if (L->va_base_disp) {
    for (unsigned j=L->va_gp;j<L->abi.n_int_args;j++)
    x64_store_mem(s,5,L->va_base_disp+(int)(j*8),(unsigned)L->abi.int_args[j],8);
  }
  for (unsigned j=0;j<x64_abi.n_arg_xmms;j++)if (L->xmm_arg_home[j]) {
    if ((L->ymm_arg_mask|L->zmm_arg_mask)&(1u<<j)) {
      int width = (L->zmm_arg_mask&(1u << j)) ? 64 : 32;
      unsigned tmp = L->tmp0;
      x64_lea_disp(s,tmp,5,L->xmm_arg_home[j]+width-1);
      x64_alu_imm32(s,4 /* and */,tmp,-width);
      if (width==64)x64_zmm_store(s,j,tmp,0);
      else x64_ymm_store(s,j,tmp,0);
    } else x64_movdqu_ldst(s,j,5,L->xmm_arg_home[j],1);
  }
  if (L->va_base_disp) {
    /* Saving all remaining SSE slots is valid even when AL is zero. It
       avoids a branch and captures the entire 128-bit register image. */
    for (unsigned j=L->va_sse;!f->x64_no_sse && j<8;j++) {
      x64_put(s,0x110f,2); /* movups [rbp+disp], xmmj */
      x64_mem_disp(s,j,5,L->va_base_disp+48+(int)(j*16));
    }
  }
#endif

  int cmp_copy_pins_ok = -1;
  static int icache_sel_trace = -1;
  if (icache_sel_trace < 0)
  icache_sel_trace = getenv("AIR_X64_ICACHE_SELECTIVE_TRACE") != NULL;

  /* Track 256-bit AVX2 YMM usage to insert vzeroupper on exits from YMM
   * blocks/ops before legacy SSE instructions, calls, or returns. Never emits
   * vzeroupper inside a pure YMM vector loop, and never emits mid-function
   * vzeroupper when a 256-bit AirVar lives in a YMM register across blocks. */
  uint64_t ymm_blk_bits[64] = {0}, vzu_blk_bits[64] = {0};
  int fn_has_ymm = 0, fn_has_v256_var = 0;
  for (unsigned v = 0; v < f->nvars; v++) {
    if (air_var_vec_bytes(&f->vars[v]) >= 32u && a->var_reg[v] >= 0) {
      fn_has_v256_var = 1;
      break;
    }
  }
  if ((f->target_features & (AIR_FEATURE_AVX2 | AIR_FEATURE_AVX512F)) && !f->x64_no_sse) {
    for (unsigned bk = 0; bk < f->nb; bk++) {
      const AirBlock *bb = &f->block[bk];
      for (unsigned vi = bb->start; vi < bb->end; vi++) {
        if (a->last[vi] && x64_op_uses_ymm(f, &f->v[vi])) {
          fn_has_ymm = 1;
          if (bk < 4096) ymm_blk_bits[bk >> 6] |= UINT64_C(1) << (bk & 63u);
          break;
        }
      }
    }
  }
  /* Emit VEX.128 for all scalar/128-bit FP ops whenever the function touches
   * YMM/ZMM state (or -march enables AVX), eliminating legacy AVX-SSE stalls
   * so vzeroupper is only required at ABI boundaries (AIR_CALL / AIR_ASM / AIR_RET). */
  s->use_vex_sse = (uint8_t)((f->use_avx || fn_has_ymm) && !f->x64_no_sse);
  if (fn_has_ymm && !s->use_vex_sse && !fn_has_v256_var && f->nb <= 4096) {
    for (unsigned bk = 0; bk < f->nb; bk++) {
      if (!(ymm_blk_bits[bk >> 6] & (UINT64_C(1) << (bk & 63u)))) continue;
      const AirBlock *bb = &f->block[bk];
      unsigned succs[2];
      unsigned ns = 0;
      if (bb->exit == AIR_NEXT && bk + 1 < f->nb) succs[ns++] = bk + 1;
      else if (bb->exit == AIR_JMP && bb->target < f->nb) succs[ns++] =
          bb->target;
      else if (bb->exit == AIR_JNZ) {
        unsigned ft = air_jnz_false(bb, bk);
        if (ft < f->nb) succs[ns++] = ft;
        if (bb->target < f->nb) succs[ns++] = bb->target;
      } else if (bb->exit == AIR_SWITCH && f->switches && bb->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[bb->target];
        if (sw->default_block < f->nb &&
              !(ymm_blk_bits[sw->default_block >> 6] & (UINT64_C(1) << (sw->default_block & 63u))))
        vzu_blk_bits[sw->default_block >> 6] |= UINT64_C(1)
            << (sw->default_block & 63u);
        for (unsigned ci = 0; ci < sw->count; ci++) {
          unsigned tb = f->switch_cases[sw->start + ci].block;
          if (tb < f->nb && !(ymm_blk_bits[tb >> 6] & (UINT64_C(1) << (tb & 63u))))
          vzu_blk_bits[tb >> 6] |= UINT64_C(1) << (tb & 63u);
        }
      }
      for (unsigned si = 0; si < ns; si++) {
        unsigned su = succs[si];
        if (!(ymm_blk_bits[su >> 6] & (UINT64_C(1) << (su & 63u))))
        vzu_blk_bits[su >> 6] |= UINT64_C(1) << (su & 63u);
      }
    }
  }
  if (f->nvars && !f->has_setjmp && !f->x64_gnu_setjmp &&
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT))) {
    sc->var_zext = (uint8_t *)calloc(f->nvars, 1);
    sc->var_sext = (uint8_t *)calloc(f->nvars, 1);
    if (sc->var_zext && sc->var_sext) {
      for (unsigned vi = 0; vi < f->nv; vi++) {
        const AirValue *vv = &f->v[vi];
        if (vv->op != AIR_VSET || vv->imm >= f->nvars) continue;
        unsigned vid = (unsigned)vv->imm;
        uint8_t zb = 8, sb = 8;
        if (!vv->aux && air_int_width(f->vars[vid].type)) {
          if (x64_val_already_zext(f, vv->a, 1)) zb = 1;
          else if (x64_val_already_zext(f, vv->a, 2)) zb = 2;
          else if (x64_val_already_zext(f, vv->a, 4)) zb = 4;
          if (x64_val_already_sext(f, vv->a, 1)) sb = 1;
          else if (x64_val_already_sext(f, vv->a, 2)) sb = 2;
          else if (x64_val_already_sext(f, vv->a, 4)) sb = 4;
        }
        if (zb > sc->var_zext[vid]) sc->var_zext[vid] = zb;
        if (sb > sc->var_sext[vid]) sc->var_sext[vid] = sb;
      }
      for (unsigned vid = 0; vid < f->nvars; vid++) {
        if (!sc->var_zext[vid]) sc->var_zext[vid] = 8;
        if (!sc->var_sext[vid]) sc->var_sext[vid] = 8;
      }
    }
  }

  /* ---- Blocks ---- */
  /* First ordinary return emits the epilogue; later ones jump to it. */
  unsigned shared_epilogue = UINT32_MAX, shared_epilogue_bytes = 0;
  int shared_fixup_overflow = 0;
  unsigned icache_pad_spent = 0;
  int prev_fell_through = 1;
  for (unsigned pos = 0; pos < f->nb; pos++) {
    unsigned k = pgo_order ? pgo_order[pos] : pos;
    if (sc->reach && !sc->reach[k]) {
      off->block[k] = s->len;
      off->end[k] = s->len;
      continue;
    }
    unsigned next_k = UINT32_MAX;
    for (unsigned npos = pos + 1; npos < f->nb; npos++) {
      unsigned cand = pgo_order ? pgo_order[npos] : npos;
      if (!sc->reach || sc->reach[cand]) {
        next_k = cand;
        break;
      }
    }
    const AirBlock *b = &f->block[k];
    /* The planner uses the same padding decision with estimated offsets; the
     * emitter knows this exact function-relative offset. */
    if (icache_on && pos && sc->icache.align_log2 && sc->icache.align_log2[k]) {
      unsigned prev = pgo_order ? pgo_order[pos-1] : pos-1;
      unsigned size = sc->icache.loop_bytes ? sc->icache.loop_bytes[k] : 0;
      int cold = prev_fell_through && sc->icache.cold_entry_pred
          && sc->icache.cold_entry_pred[k] == prev && !icache_bias;
      unsigned pad = air_x64_icache_header_pad_policy(f,prev_fell_through?prev:UINT32_MAX,k,s->len,sc->icache.align_log2[k],
                                                     size,icache_pad_spent,cold);
      if (cold && pad && icache_sel_trace)
      fprintf(stderr,"ICACHE_COLD16 block=%u pred=%u off=%u pad=%u loop_bytes=%u\n",
                k,prev,(unsigned)s->len,pad,size);
      /* The phase bias is emitted after alignment on purpose: it shifts the
       * header away from the boundary again to reproduce the placement
       * sensitivity measurements. Zero in normal use. */
      unsigned bias = k == icache_bias_block ? icache_bias : 0;
      /* Pad only where it buys a 64B line boundary for the loop: with the
       * estimate the loop then spans fewer lines than it would starting at
       * the current offset. Otherwise the NOPs only grow the hot section. */
      if (pad) {
        if (pad > 8 && (sc->icache.align_log2[k] & AIR_X64_ICACHE_SELECTIVE16_REQUEST) &&
            (f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16) &&
            icache_sel_trace)
        fprintf(stderr,"ICACHE_SELECTIVE16 block=%u off=%u pad=%u loop_bytes=%u\n",
                  k,(unsigned)s->len,pad,size);
        if (!x64_ensure(s, pad + bias)) return 0;
        x64_pad_nops(s, pad);
        x64_pad_nops(s, bias);
        if (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) icache_pad_spent += pad;
        if (f->x64_opt_stats) {
          f->x64_opt_stats->icache_aligned++;
          f->x64_opt_stats->icache_pad_bytes += pad + bias;
        }
      }
    }
    off->block[k] = s->len;
    if (sw_active && k == sw_slow_entry) {
      if (!x64_ensure(s, 128)) return 0;
      x64_emit_prologue(s, f, L);
    }
    if (fn_has_ymm && k < 4096 &&
        (vzu_blk_bits[k >> 6] & (UINT64_C(1) << (k & 63u)))) {
      if (!x64_ensure(s, 16)) return 0;
      x64_vzeroupper(s);
    }
    if (f->x64_cfi&&pos&&!L->leaf_noframe) {
      x64_cfi_emit(f,L,s->len,-3,0);
      x64_cfi_emit(f,L,s->len,5,-16);
      for (int i=0;i<L->n_saved_gprs;i++)x64_cfi_emit(f,L,s->len,L->saved_gpr_list[i],-24-i*8);
    }
    if (L->holes&&L->holes->residency&&!x64_region_emit(s,L,k,1))return 0;
    int ymm_dirty = 0;
    int zf_val = -1;
    int cmp_val = -1; /* last AIR_ICMP whose full EFLAGS (CMP/TEST) are live */
    int tail_returned = 0, abi_return_live = 0;

    /* Check if block ends with JNZ of a single-use ICMP that is the last live
     * instruction in the block (so its operands cannot be clobbered before exit). */
    unsigned fp_choice = UINT32_MAX;
    int fused_cmp = -1, flags_copy = -1;
    unsigned fp_branch_cc = 0, flags_copy_cc = 0;
    if (b->exit == AIR_JNZ) {
      unsigned cid = b->result;
      if (cid >= b->start && cid < b->end &&
          (f->v[cid].op == AIR_ICMP || f->v[cid].op == AIR_ZERO) &&
          (a->last[cid] == b->end + 1 || a->spill[cid]==AIR_CMP_SELECT_FUSED)) {
        fused_cmp = x64_terminal_cmp(f,a,b);
        if (fused_cmp<0 && f->v[cid].op == AIR_ICMP)flags_copy =
            x64_cmp_var_copy(f, a, b, cid, &cmp_copy_pins_ok);
      }
    }

    unsigned exit_call = forward_calls ? x64_exit_call(f, a, L, k, fused_cmp) : UINT32_MAX;
    X64LowStoreSinks low_sinks = {0};
    if (L->narrow_store_load)low_sinks = x64_store_only_loads(f,L,b);

    /* Adjacent indexed accesses can share a materialized literal base.
     * Track the emitted offset, not IR adjacency: dead address nodes emit
     * nothing, but any intervening instruction invalidates the scratch. */
    unsigned base_end = UINT_MAX, vec_mem_at = UINT_MAX, vec_base = 0;
    unsigned scalar_mem_at = UINT_MAX, zext32_at = UINT_MAX;
    unsigned skip_folded_ext = UINT32_MAX;
    unsigned skip_vset_id = UINT32_MAX;
    unsigned disp_ov_zext = UINT32_MAX, disp_ov_shr = UINT32_MAX,
        disp_ov_vset = UINT32_MAX;
    unsigned disp_ov_reg = 0;
    unsigned folded_tpoff_id = UINT32_MAX, folded_tpoff_use = UINT32_MAX;
    X64MemRmw active_rmw = {0};
    int active_rmw_valid = 0;
    X64MemOpnd scalar_mem = {0};
    uint64_t base_literal = 0;
    X64StoreLiteral store_literal = {.end = UINT_MAX};
    sc->rbp_cache.end = UINT_MAX;
    L->redir_val = UINT32_MAX;
    for (unsigned i = b->start; i < b->end; i++) {
      if (!x64_ensure(s, 512)) {
        return 0;
      }
      s->value_pos = i;
      unsigned pre_seg_len = s->len;
      if (!x64_run_seg_moves(s,f,a,L,i)) return 0;
      if (s->len != pre_seg_len) {
        zf_val = -1;
        cmp_val = -1;
        sc->rbp_cache.end = UINT_MAX;
        L->redir_val = UINT32_MAX;
      }
      const AirValue *v = &f->v[i];
      if (keep_value_offsets) off->value[i] = s->len;
      if (L->pair_return && b->exit == AIR_RET) continue;
      if (L->holes && L->holes->residency && L->holes->residency->trace>=3) {
        const X64RaBinding *ra = L->holes->residency;
        int h = v->op == AIR_VSET || v->op == AIR_VGET ? (int)v->imm : -1;
        fprintf(stderr,"ssa-emit off=%zx b=%u vi=%u op=%d args=%u,%u,%u imm=%lld id=%u r=%d s=%d last=%u skip=%u h=%d hid=%u hr=%d hs=%d\n",
          (size_t)s->len,k,i,(int)v->op,v->a,v->b,v->c,(long long)v->imm,ra->ids[i],a->reg[i],a->spill[i],a->last[i],ra->skip[i],h,
          h>=0?ra->var_ids[h]:0,h>=0?a->var_reg[h]:-1,h>=0?a->var_slot[h]:-1);
      }
      if ((L->holes && L->holes->residency && L->holes->residency->skip[i]) ||
          !a->last[i] || v->op == AIR_NOP || v->op == AIR_IMM ||
          a->spill[i] == AIR_FRAME_FOLDED || a->spill[i] == X64_REMAT) continue;
      if ((int)i == fused_cmp) continue;
      if (i == skip_folded_ext) {
        skip_folded_ext = UINT32_MAX;
        continue;
      }
      if (i == skip_vset_id) {
        skip_vset_id = UINT32_MAX;
        continue;
      }
      if (i == disp_ov_vset) {
        disp_ov_vset = UINT32_MAX;
        continue;
      }
      if (i == disp_ov_zext) {
        unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
        x64_zext(s, dst, disp_ov_reg, 1);
        x64_store_result_gpr(s, a, L, i, dst);
        disp_ov_zext = UINT32_MAX;
        zf_val = -1;
        cmp_val = -1;
        continue;
      }
      if (i == disp_ov_shr) {
        unsigned sh = (unsigned)f->v[v->b].imm;
        x64_shift_imm_width(s, 5 /* shr */, disp_ov_reg, (uint8_t)sh, 0 /* 32-bit */);
        disp_ov_shr = UINT32_MAX;
        zf_val = -1;
        cmp_val = -1;
        continue;
      }
      if (active_rmw_valid && i == active_rmw.op_id) continue;
      if ((v->op == AIR_SHL || v->op == AIR_SHR) &&
          a->last[i] > i + 1u && a->last[i] <= b->end) {
        unsigned rot_u = a->last[i] - 1u;
        unsigned rs1 = 0, rs2 = 0;
        if (x64_try_fold_rotate(f, a, L, b, rot_u, NULL, NULL, NULL, &rs1, &rs2) &&
            (rs1 == i || rs2 == i))
        continue;
      }

      if (L->scalar_fp_mem && (v->op == AIR_LOAD || v->op == AIR_VGET) &&
          x64_scalar_mem_rhs(f, a, L, b, i, &scalar_mem)) {
        scalar_mem_at = a->last[i] - 1;
        continue;
      }
      if (v->op == AIR_LOAD && !active_rmw_valid &&
          !air_mem_is_volatile(v) && !((unsigned)v->aux & 32u) &&
          (((unsigned)v->aux & 15u) == 4u || ((unsigned)v->aux & 15u) == 8u) &&
          a->last[i] > i + 1u && a->last[i] <= b->end) {
        unsigned op_cand = a->last[i] - 1u;
        AirOp cop = f->v[op_cand].op;
        if ((cop == AIR_ADD || cop == AIR_SUB || cop == AIR_AND ||
             cop == AIR_OR || cop == AIR_XOR) &&
            x64_try_fold_mem_rmw(f, a, L, b, k, i, op_cand,
                                 fused_cmp, flags_copy, fp_branch_cc, &active_rmw)) {
          active_rmw_valid = 1;
          continue;
        }
      }
      if (v->op == AIR_LOAD || (v->op == AIR_VGET && x64_vget_stack_disp(f, a, L, i, NULL))) {
        X64MemOpnd fold_chk;
        int folded = 0;
        unsigned last_i = a->last[i];
        if (last_i == b->end + 1u) {
          if (b->exit == AIR_JMPI &&
              x64_try_fold_mem_jmpi(f, a, L, b, k, &fold_chk) && fold_chk.load_id == i) {
            folded = 1;
          } else if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
              x64_try_fold_mem_masked(f, a, L, b, k, &fold_chk) && fold_chk.load_id == i) {
            folded = 1;
          } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
                     x64_try_fold_mem_zero(f, a, L, b, k, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
                     x64_try_fold_mem_alu_ex(f, a, L, b, k, (unsigned)fused_cmp, fused_cmp,
                                             sc->var_zext, sc->var_sext, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          } else if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
                     a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
                     x64_try_fold_mem_zero(f, a, L, b, k, b->result, b->end, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          }
        } else if (last_i > i + 1u && last_i <= b->end) {
          unsigned c = last_i - 1u;
          if (x64_try_fold_mem_alu_ex(f, a, L, b, k, c, fused_cmp,
                                      sc->var_zext, sc->var_sext, &fold_chk) &&
              fold_chk.load_id == i) {
            folded = 1;
          } else if ((int)c == fused_cmp && f->v[c].op == AIR_ZERO &&
                     x64_try_fold_mem_zero(f, a, L, b, k, f->v[c].a, c, &fold_chk) &&
                     fold_chk.load_id == i) {
            folded = 1;
          } else if (f->v[c].op == AIR_ZEXT || f->v[c].op == AIR_SEXT || f->v[c].op == AIR_COPY) {
            unsigned lc = a->last[c];
            if (lc == b->end + 1u) {
              if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
                  x64_try_fold_mem_masked(f, a, L, b, k, &fold_chk) &&
                  fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
                         x64_try_fold_mem_zero(f, a, L, b, k, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
                         x64_try_fold_mem_alu_ex(f, a, L, b, k, (unsigned)fused_cmp, fused_cmp,
                                                 sc->var_zext, sc->var_sext, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
                         a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
                         x64_try_fold_mem_zero(f, a, L, b, k, b->result, b->end, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              }
            } else if (lc > c + 1u && lc <= b->end) {
              unsigned c2 = lc - 1u;
              if (x64_try_fold_mem_alu_ex(f, a, L, b, k, c2, fused_cmp,
                                          sc->var_zext, sc->var_sext, &fold_chk) &&
                  fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              } else if ((int)c2 == fused_cmp && f->v[c2].op == AIR_ZERO &&
                         x64_try_fold_mem_zero(f, a, L, b, k, f->v[c2].a, c2, &fold_chk) &&
                         fold_chk.load_id == i && fold_chk.ext_id == c) {
                folded = 1;
              }
            }
          }
        }
        if (folded) {
          if (fold_chk.ext_id != UINT32_MAX) skip_folded_ext = fold_chk.ext_id;
          continue;
        }
      }

      /* Save wide graph homes before vzeroupper invalidates their upper lanes. */
      if (L->graph_splits && v->op==AIR_CALL && !x64_graph_call_bridge(s,f,a,L,b,i,0)) return 0;
      int prev_zf = zf_val;
      int prev_cmp = cmp_val;
      zf_val = -1;
      cmp_val = -1;
      const int gpr_only_asm = v->op == AIR_RAW_ASM &&
          air_raw_asm_gpr_only(&f->asms[v->aux]);
      if (fn_has_ymm && (ymm_dirty || fn_has_v256_var || s->use_vex_sse) &&
          (v->op == AIR_CALL || (v->op == AIR_RAW_ASM && !gpr_only_asm))) {
        /* Clean upper YMM/ZMM state at ABI/unknown asm boundaries. A checked
         * GPR-only fragment has no vector state effects or transition; leave
         * live wide register values and the dirty-state tracking intact. */
        x64_vzeroupper(s);
        ymm_dirty = 0;
      } else if (fn_has_ymm && !s->use_vex_sse && ymm_dirty &&
                 !gpr_only_asm && x64_op_uses_legacy_sse(f, v)) {
        int v256_live = fn_has_v256_var;
        if (!v256_live) {
          for (unsigned u = b->start; u < i; u++) {
            if (air_val_vec_bytes(&f->v[u]) >= 32u && a->last[u] > i && x64_reg_at(a,u,i) >= 0) {
              v256_live = 1;
              break;
            }
          }
        }
        if (!v256_live) {
          x64_vzeroupper(s);
          ymm_dirty = 0;
        }
      }

      unsigned debug_start = s->len;
      switch (v->op) {
        case AIR_ARG : {
          if (pn_entry) break;
          unsigned idx = (unsigned)v->imm;
          if (air_x64_vec_arg_bytes(f->param_f64[idx]) || (f->param_stack && f->param_stack[idx].size)) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
            int d = L->arg_loc[idx];
            int width = L->arg_is_reg[idx] ? (int)air_x64_vec_arg_bytes(f->param_f64[idx]) : 0;
            if (air_x64_vec_arg_bytes(f->param_f64[idx])&&L->arg_is_reg[idx])d =
                L->xmm_arg_home[d];
            x64_lea_disp(s,dst,5,width>16?d+width-1:d);
            if (width>16)x64_alu_imm32(s,4 /* and */,dst,-width);
            x64_store_result_gpr(s,a,L,i,dst);
          } else if (air_is_xmm_type(v->type)) {
            int ahome, aspill;
            x64_selected_home(s, a, L, i, 1, &ahome, &aspill);
            if (ahome < 0 && x64_spill_is_fp_gpr(aspill)) {
              unsigned gpr = x64_spill_fp_gpr(aspill);
              if (L->arg_is_reg[idx]) {
                x64_movq_f2i(s, gpr, (unsigned)L->arg_loc[idx], f->use_avx);
              } else {
                x64_load_mem(s, gpr, 5 /* rbp */, L->arg_loc[idx],
                           v->type == AIR_F32 ? 4 : 8, 0);
              }
            } else {
              unsigned dst = a->reg[i] >= 0
                  ? (unsigned)a->reg[i] : x64_xmm_tmp0;
              if (L->arg_is_reg[idx]) {
                if (dst != (unsigned)L->arg_loc[idx])
                x64_movapd(s, dst, (unsigned)L->arg_loc[idx]);
              } else {
                x64_movsd_load(s, dst, 5 /* rbp */, L->arg_loc[idx]);
              }
              x64_store_result_xmm(s, a, L, i, dst);
            }
          } else if (a->reg[i] >= 0) {
            unsigned dst = (unsigned)a->reg[i];
            if (L->arg_is_reg[idx]) {
              if (dst != (unsigned)L->arg_loc[idx])
              x64_mov(s, dst, (unsigned)L->arg_loc[idx]);
            } else {
              x64_load_mem(s, dst, 5 /* rbp */, L->arg_loc[idx], 8, 0);
            }
          } else if (a->spill[i] >= 0) {
            if (L->arg_is_reg[idx]) {
              x64_store_mem(s, 5 /* rbp */, x64_spill_disp(L, a->spill[i]),
                          (unsigned)L->arg_loc[idx], 8);
            } else {
              x64_load_mem(s, L->tmp0, 5 /* rbp */, L->arg_loc[idx], 8, 0);
              x64_store_mem(s, 5 /* rbp */, x64_spill_disp(L, a->spill[i]), L->tmp0, 8);
            }
          }
          break;
        }
        case AIR_COPY : {
          if (air_is_xmm_type(v->type)) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            unsigned src = x64_read_xmm(s, f, a, L, v->a, dst);
            if (v->type == AIR_SVEC) {
              unsigned vb = air_val_vec_bytes(v);
              x64_vec_mov(s, vb, dst, src);
              x64_store_result_vec(s, a, L, i, vb, dst);
            } else {
              x64_movapd(s, dst, src);
              x64_store_result_xmm(s, a, L, i, dst);
            }
          } else {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
            unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
            AirType st = f->v[v->a].type;
            int noop_ext = 1;
            if (air_int_width(v->type) == 64 && air_int_width(st) == 32) {
              if (air_int_signed(st)) {
                if (!x64_val_phys_sext(f, sc->var_sext, v->a, 4)) {
                  x64_sext(s, dst, src, 4);
                  noop_ext = 0;
                }
              } else {
                if (!x64_val_phys_zext(f, sc->var_zext, v->a, 4)) {
                  x64_zext(s, dst, src, 4);
                  noop_ext = 0;
                }
              }
            }
            if (noop_ext && a->reg[i] < 0) {
              x64_store_result_gpr(s, a, L, i, src);
            } else {
              if (noop_ext) x64_mov(s, dst, src);
              x64_store_result_gpr(s, a, L, i, dst);
            }
          }
          break;
        }
        case AIR_VGET : {
          unsigned reload = L->reload_from ? L->reload_from[i] : 0;
          unsigned vid = (unsigned)v->imm;
          int vreg, vslot;
          x64_var_home(a, L, i, vid, &vreg, &vslot);
          if (air_is_xmm_type(v->type)) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            unsigned vb = air_var_vec_bytes(&f->vars[vid]);
            if (air_val_vec_bytes(v) > vb) vb = air_val_vec_bytes(v);
            if (reload) {
              if (dst != reload-1) x64_movapd(s, dst, reload-1);
            } else if (vreg >= 0) {
              if (vb)
              x64_vec_mov(s, vb, dst, (unsigned)vreg);
              else if (air_is_xmm_type(f->vars[vid].type))
              x64_movapd(s, dst, (unsigned)vreg);
              else
              x64_movq_i2f(s, dst, (unsigned)vreg, f->use_avx);
            } else if (x64_spill_is_fp_gpr(vslot)) {
              x64_movq_i2f(s, dst, x64_spill_fp_gpr(vslot), f->use_avx);
            } else if (f->vars[vid].type == AIR_SVEC) {
              x64_vec_load(s, air_var_vec_bytes(&f->vars[vid]), dst, 5 /* rbp */, x64_var_disp(L, vslot));
            } else {
              x64_movsd_load(s, dst, 5 /* rbp */, x64_var_disp(L, vslot));
            }
            if (v->type == AIR_SVEC) x64_store_result_vec(s, a, L, i, air_val_vec_bytes(v), dst);
            else x64_store_result_xmm(s, a, L, i, dst);
          } else {
            unsigned vset_r = 0;
            unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
            int alu_redir = (retarget_vs == UINT32_MAX &&
                x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
            unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
            : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
            if (reload) {
              x64_mov(s, dst, reload-1);
            } else if (vreg >= 0) {
              if (air_is_xmm_type(f->vars[vid].type)) {
                x64_movq_f2i(s, dst, (unsigned)vreg, f->use_avx);
              } else if (retarget_vs == UINT32_MAX && !alu_redir && a->reg[i] < 0) {
                x64_store_result_gpr(s, a, L, i, (unsigned)vreg);
                break;
              } else {
                x64_mov(s, dst, (unsigned)vreg);
              }
            } else if (x64_spill_is_fp_gpr(vslot)) {
              x64_mov(s, dst, x64_spill_fp_gpr(vslot));
            } else {
              int32_t vdisp = x64_var_disp(L, vslot);
              if (!L->leaf_noframe && L->rbp_cache && s->len == L->rbp_cache->end &&
                vdisp == L->rbp_cache->disp) {
                unsigned cached = L->rbp_cache->reg;
                x64_mov(s, dst, cached);
                if (dst != cached) L->rbp_cache->end = UINT_MAX;
              } else {
                unsigned pre_len = s->len;
                x64_load_mem(s, dst, 5 /* rbp */, vdisp, 8, 0);
                if (!L->leaf_noframe && L->rbp_cache && pre_len == L->rbp_cache->end &&
                  dst != L->rbp_cache->reg && vdisp != L->rbp_cache->disp)
                L->rbp_cache->end = s->len;
              }
            }
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else if (alu_redir) {
              L->redir_val = i;
              L->redir_reg = dst;
            }
            else x64_store_result_gpr(s, a, L, i, dst);
          }
          break;
        }
        case AIR_VSET : {
          unsigned vid = (unsigned)v->imm;
          int vreg, vslot;
          x64_var_home(a, L, i, vid, &vreg, &vslot);
          if ((int)i == flags_copy) {
            unsigned src = (unsigned)x64_reg_at(a,v->a,s->value_pos);
            if (vreg >= 0) x64_mov(s, (unsigned)vreg, src);
            else x64_store_mem(s, 5 /* rbp */, x64_var_disp(L, vslot), src, 8);
            break;
          }
          if (air_is_xmm_type(f->vars[vid].type)) {
            if (vreg >= 0) {
              if (air_is_xmm_type(f->v[v->a].type)) {
                unsigned src = x64_read_xmm(s, f, a, L, v->a, (unsigned)vreg);
                if (f->vars[vid].type == AIR_SVEC)
                x64_vec_mov(s, air_var_vec_bytes(&f->vars[vid]), (unsigned)vreg, src);
                else
                x64_movapd(s, (unsigned)vreg, src);
              } else {
                unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
                x64_movq_i2f(s, (unsigned)vreg, src, f->use_avx);
              }
            } else if (x64_spill_is_fp_gpr(vslot)) {
              unsigned dgpr = x64_spill_fp_gpr(vslot);
              if (air_is_xmm_type(f->v[v->a].type)) {
                int sr, ssp;
                x64_selected_home(s, a, L, v->a, 0, &sr, &ssp);
                if (sr < 0 && x64_spill_is_fp_gpr(ssp)) {
                  x64_mov(s, dgpr, x64_spill_fp_gpr(ssp));
                } else {
                  unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
                  x64_movq_f2i(s, dgpr, src, f->use_avx);
                }
              } else {
                unsigned src = x64_read_gpr(s, f, a, L, v->a, dgpr);
                x64_mov(s, dgpr, src);
              }
            } else if (air_is_xmm_type(f->v[v->a].type)) {
              unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
              if (f->vars[vid].type == AIR_SVEC)
              x64_vec_store(s, air_var_vec_bytes(&f->vars[vid]), src, 5 /* rbp */, x64_var_disp(L, vslot));
              else
              x64_movsd_store(s, 5 /* rbp */, x64_var_disp(L, vslot), src);
            } else if (f->vars[vid].type == AIR_SVEC) {
              s->failed = 1;
            } else {
              unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
              x64_store_mem(s, 5 /* rbp */, x64_var_disp(L, vslot), src, 8);
            }
          } else {
            if (vreg >= 0) {
              if (air_is_xmm_type(f->v[v->a].type)) {
                unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
                x64_movq_f2i(s, (unsigned)vreg, src, f->use_avx);
              } else {
                unsigned src = x64_read_gpr(s, f, a, L, v->a, (unsigned)vreg);
                x64_mov(s, (unsigned)vreg, src);
              }
            } else if (air_is_xmm_type(f->v[v->a].type)) {
              unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
              if (f->vars[vid].type == AIR_SVEC)
              x64_vec_store(s, air_var_vec_bytes(&f->vars[vid]), src, 5 /* rbp */, x64_var_disp(L, vslot));
              else
              x64_movsd_store(s, 5 /* rbp */, x64_var_disp(L, vslot), src);
            } else if (f->vars[vid].type == AIR_SVEC) {
              s->failed = 1;
            } else {
              unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
              int32_t vdisp = x64_var_disp(L, vslot);
              x64_store_mem(s, 5 /* rbp */, vdisp, src, 8);
              if (!L->leaf_noframe && L->rbp_cache) {
                L->rbp_cache->end = s->len;
                L->rbp_cache->disp = vdisp;
                L->rbp_cache->reg = (uint8_t)src;
              }
            }
            if (f->v[v->a].op != AIR_IMM) {
              zf_val = prev_zf;
              cmp_val = prev_cmp;
            }
          }
          break;
        }
        case AIR_FRAME_ADDR : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          unsigned dst = retarget_vs != UINT32_MAX ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          int64_t disp = (int64_t)L->frame_base_disp +(int64_t)v->imm;
          x64_frame_address(s, dst, disp);
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else x64_store_result_gpr(s, a, L, i, dst);
          if (disp >= INT32_MIN && disp <= INT32_MAX) {
            zf_val = prev_zf;
            cmp_val = prev_cmp;
          }
          break;
        }
        case AIR_PIN_GET : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          x64_mov(s, dst, (unsigned)v->aux);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_PIN_SET : {
          unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          int pidx = -1;
          for (int p = 0; p < f->npins; p++)
          if (f->pin_regs[p] == v->aux) {
            pidx = p;
            break;
          }
          if (pidx >= 0)
          x64_store_mem(s, 5 /* rbp */, x64_pin_disp(L, pidx), src, 8);
          x64_mov(s, (unsigned)v->aux, src);
          break;
        }
        case AIR_SYSV_VA_START : {
          if (!L->va_base_disp)return 0;
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned scratch = addr == L->tmp1 ? L->tmp2 : L->tmp1;
          uint64_t offsets = (uint64_t)(48+L->va_sse*16) << 32 | L->va_gp*8;
          x64_imm(s,scratch,offsets);
          x64_store_mem(s,addr,0,scratch,8);
          x64_lea_disp(s,scratch,5,16+(int)L->va_stack*8);
          x64_store_mem(s,addr,8,scratch,8);
          x64_lea_disp(s,scratch,5,L->va_base_disp);
          x64_store_mem(s,addr,16,scratch,8);
          break;
        }
        case AIR_STACK_SAVE :
        x64_store_result_gpr(s,a,L,i,4 /* rsp */);
        break;
        case AIR_STACK_RESTORE : {
          unsigned src = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          x64_mov(s,4,src);
          break;
        }
        case AIR_STACK_ALLOC : {
          unsigned bytes = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned alignment = (unsigned)v->aux;
          if (alignment<L->out_align)alignment = L->out_align;
          /* RBP remains the fixed home of all spills, locals and incoming
           parameters. Re-establish the outgoing argument area below the
           VLA: a >6-argument SysV call must never overwrite its first bytes. */
          x64_rr(s,0x2b,4,bytes);
          x64_alu_imm32(s,4 /* and */,4,-(int32_t)alignment);
          x64_store_result_gpr(s,a,L,i,4);
          if (L->out_arg_bytes)x64_alu_imm32(s,5 /* sub */,4,L->out_arg_bytes);
          break;
        }
        case AIR_PIN_ADDR : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          x64_lea_disp(s, dst, 5 /* rbp */, x64_pin_disp(L, v->aux));
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_X64_ABS_ADDR32 : {
          if (v->symbol_kind == AIR_SYMBOL_X64_TLS_TPOFF) {
            unsigned fuse_u = x64_tpoff_seg_fold_target(f, a, L, b, i);
            if (fuse_u != UINT32_MAX) {
              folded_tpoff_id = i;
              folded_tpoff_use = fuse_u;
              break;
            }
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
            x64_put_rex_opt(s, 1, 0, 0, dst);
            x64_put(s, 0xc7, 1);
            x64_put(s, x64_modrm(0, dst), 1);
            unsigned site = s->len;
            x64_put(s, 0, 4);
            if (!x64_record_blob_ref(off, site, v->aux, (int64_t)v->imm, X64_REF_TPOFF32))
            return 0;
            x64_store_result_gpr(s, a, L, i, dst);
            break;
          }
          if (v->symbol_kind == AIR_SYMBOL_X64_GOTPCRELX) {
            if (!f->is_aot || AIR_X64_WIN64 || v->imm) return 0;
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
            /* REX.W MOV reg,[RIP+disp32], precisely the opcode the ELF
           * linker can relax to LEA for nonpreemptible definitions. */
            unsigned site = x64_mov_gottpoff(s, dst);
            if (!x64_record_blob_ref(off, site, v->aux, 0, X64_REF_REX_GOTPCRELX))
            return 0;
            x64_store_result_gpr(s, a, L, i, dst);
            break;
          }
          if (v->symbol_kind == AIR_SYMBOL_X64_TLS_GOTTPOFF) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
            unsigned site = x64_mov_gottpoff(s, dst);
            if (!x64_record_blob_ref(off, site, v->aux, (int64_t)v->imm, X64_REF_GOTTPOFF))
            return 0;
            x64_store_result_gpr(s, a, L, i, dst);
            break;
          }
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned sign = v->type == AIR_I64;
          if (sign) {
            /* REX.W C7 /0: a sign-extended immediate can name the high
             canonical kernel image, unlike B8 without REX.W. */
            x64_put_rex_opt(s,1,0,0,dst);
            x64_put(s,0xc7,1);
            x64_put(s,x64_modrm(0,dst),1);
          } else {
            x64_put_rex_opt(s,0,0,0,dst);
            x64_put(s,0xb8+(dst&7),1);
          }
          unsigned site = s->len;
          x64_put(s,0,4);
          if (!x64_record_blob_ref(off,site,v->aux,(int64_t)v->imm,3+(int)sign))return 0;
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_DATA_ADDR : {
          if (x64_rip_data_can_skip(f, a, L, b, k, i, fused_cmp, flags_copy,
                                  fp_branch_cc, sc->var_zext, sc->var_sext)) {
            break;
          }
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          unsigned dst = retarget_vs != UINT32_MAX ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned site = x64_lea_rip(s, dst);
          if (!x64_record_blob_ref(off, site, v->aux, (int64_t)v->imm, 0)) {
            return 0;
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_SHORT_ADDR : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned site = x64_lea_rip(s, dst);
          if (!x64_record_blob_ref(off, site, v->aux, 0, 1)) {
            return 0;
          }
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_LADDR : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned site = x64_lea_rip(s, dst);
          if (!x64_record_laddr(off, site, (unsigned)v->aux)) {
            return 0;
          }
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_ZERO : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          int wide = air_int_width(f->v[v->a].type) != 32;
          x64_test_rr_width(s, src, src, wide);
          x64_setcc(s, 0x4u /* sete */, dst);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_NEG : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          int alu_redir = (retarget_vs == UINT32_MAX &&
                           x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
          unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          int wide = air_int_width(v->type) != 32;
          x64_mov(s, dst, src);
          x64_neg_width(s, dst, wide);
          if (retarget_vs == UINT32_MAX && !alu_redir) zf_val = (int)i;
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else if (alu_redir) {
            L->redir_val = i;
            L->redir_reg = dst;
          }
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_BNOT : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          int alu_redir = (retarget_vs == UINT32_MAX &&
                           x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
          unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          int wide = air_int_width(v->type) != 32;
          x64_mov(s, dst, src);
          x64_not_width(s, dst, wide);
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else if (alu_redir) {
            L->redir_val = i;
            L->redir_reg = dst;
          }
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_X64_TZCNT : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s,f,a,L,v->a,dst);
          x64_tzcnt(s,dst,src,(unsigned)v->aux);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_BMI : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned data = x64_read_gpr(s,f,a,L,v->a,dst);
          unsigned ctl = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          x64_bmi(s,dst,data,ctl,(unsigned)v->aux);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_CRC32 : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned acc = x64_read_gpr(s,f,a,L,v->a,dst);
          unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          if (src==dst&&acc!=dst) {
            x64_mov(s,L->tmp1,src);
            src = L->tmp1;
          }
          x64_mov(s,dst,acc);
          x64_crc32(s,dst,src,(unsigned)v->aux);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_BSR32 : case AIR_X64_BSR64 : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          x64_bsr(s, dst, src,v->op==AIR_X64_BSR64);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_X64_ROR_IMM : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          unsigned dst = retarget_vs != UINT32_MAX ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned lhs = x64_read_gpr(s,f,a,L,v->a,dst);
          unsigned rbits = (unsigned)v->aux >> 8,
              rcnt = (unsigned)v->aux & 255u;
          if ((f->target_features & AIR_FEATURE_BMI2) && dst != lhs) {
            x64_rorx_imm(s, dst, lhs, rbits, rcnt);
          } else {
            x64_mov(s,dst,lhs);
            x64_ror_imm(s,dst,rbits,rcnt);
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_CTZ : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          x64_ctz(s, dst, src, (unsigned)v->aux, L->tmp1);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_SEXT : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          int alu_redir = (retarget_vs == UINT32_MAX &&
                           x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
          unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned src = (v->a + 1u == i && x64_call_result_feeds_ext(f, a, b, v->a))
              ? (unsigned)x64_result_gpr
          : x64_read_gpr(s, f, a, L, v->a, dst);
          if ((v->aux == 4 && air_int_width(v->type) == 32) ||
            x64_val_phys_sext(f, sc->var_sext, v->a, v->aux)) {
            if (retarget_vs == UINT32_MAX && !alu_redir && a->reg[i] < 0) {
              x64_store_result_gpr(s, a, L, i, src);
              break;
            }
            x64_mov(s, dst, src);
          } else {
            x64_sext(s, dst, src, v->aux);
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else if (alu_redir) {
            L->redir_val = i;
            L->redir_reg = dst;
          }
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_ZEXT : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          int alu_redir = (retarget_vs == UINT32_MAX &&
                           x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
          unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned src = x64_read_gpr(s, f, a, L, v->a, dst);
          if (i == zext32_at ||
            (v->aux == 4 && air_int_width(v->type) == 32) ||
            (v->aux == 4 && (combine_zext32 || f->v[v->a].op == AIR_MUL) &&
             x64_alu_feeds_zext32(f, a, L, b, v->a, i) &&
             /* A folded 64-bit rotate bypasses the dword ALU emission. */
             !x64_try_fold_rotate(f, a, L, b, v->a, NULL, NULL, NULL, NULL, NULL)) ||
            x64_val_phys_zext(f, sc->var_zext, v->a, v->aux)) {
            if (retarget_vs == UINT32_MAX && !alu_redir && a->reg[i] < 0) {
              x64_store_result_gpr(s, a, L, i, src);
              break;
            }
            x64_mov(s, dst, src);
          } else {
            x64_zext(s, dst, src, v->aux);
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else if (alu_redir) {
            L->redir_val = i;
            L->redir_reg = dst;
          }
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_ADD : case AIR_SUB : case AIR_MUL :
        case AIR_AND : case AIR_OR : case AIR_XOR : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          unsigned dst = retarget_vs != UINT32_MAX ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          {
            unsigned rsrc = 0, rbits = 0, rcnt = 0;
            if ((v->op == AIR_OR || v->op == AIR_XOR || v->op == AIR_ADD) &&
              x64_try_fold_rotate(f, a, L, b, i, &rsrc, &rbits, &rcnt, NULL, NULL)) {
              if ((f->target_features & AIR_FEATURE_BMI2) && dst != rsrc) {
                x64_rorx_imm(s, dst, rsrc, rbits, rcnt);
              } else {
                x64_mov(s, dst, rsrc);
                x64_ror_imm(s, dst, rbits, rcnt);
              }
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else x64_store_result_gpr(s, a, L, i, dst);
              break;
            }
          }
          int is_i32 = air_int_width(v->type) == 32;
          int wide = !is_i32 && !((v->op == AIR_MUL || combine_zext32) &&
              x64_alu_feeds_zext32(f, a, L, b, i, a->last[i] - 1));
          int sets_zf = (wide || is_i32) && retarget_vs == UINT32_MAX;
          if (v->op == AIR_ADD || v->op == AIR_SUB) {
            const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
            if (ap && ap->is_lea) {
              int32_t disp = ap->disp;
              unsigned base_r = X64_ADDR_NONE;
              int idx_r = -1;
              if (ap->base == X64_ADDR_FRAME_BASE) {
                int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
                if (fd < INT32_MIN || fd > INT32_MAX) return 0;
                base_r = 5 /* rbp */;
                disp = (int32_t)fd;
              } else if (ap->base < f->nv) {
                base_r = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
              }
              if (ap->index != X64_ADDR_NONE) {
                idx_r = (ap->index == ap->base && base_r < 16)
                    ? (int)base_r
                : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
              }
              if (base_r == X64_ADDR_NONE) {
                x64_lea_index_disp_width(s, dst, (unsigned)idx_r, ap->scale, disp, wide);
              } else if (idx_r < 0) {
                x64_lea_disp_width(s, dst, base_r, disp, wide);
              } else {
                x64_lea_scaled_disp_width(s, dst, base_r, (unsigned)idx_r, ap->scale, disp, wide);
              }
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else x64_store_result_gpr(s, a, L, i, dst);
              if ((ap->base == X64_ADDR_FRAME_BASE || ap->base >= f->nv || f->v[ap->base].op != AIR_IMM) &&
                (ap->index == X64_ADDR_NONE || f->v[ap->index].op != AIR_IMM)) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
              }
              break;
            }
          }
          {
            X64MemOpnd mo;
            if (v->op != AIR_MUL &&
              x64_try_fold_mem_alu_ex(f, a, L, b, k, i, fused_cmp,
                                      sc->var_zext, sc->var_sext, &mo)) {
              if (!mo.is_rip && x64_reg_at(a, mo.other_id, s->value_pos) != (int)dst) {
                if (mo.base_reg == dst) {
                  x64_mov(s, L->tmp1, mo.base_reg);
                  mo.base_reg = L->tmp1;
                  if (mo.index_reg == (int)dst) mo.index_reg = (int)L->tmp1;
                } else if (mo.index_reg == (int)dst) {
                  x64_mov(s, L->tmp2, (unsigned)mo.index_reg);
                  mo.index_reg = (int)L->tmp2;
                }
              }
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, dst);
              x64_mov(s, dst, lhs);
              unsigned mop = v->op == AIR_ADD ? 0x03u : v->op == AIR_SUB ? 0x2bu
              : v->op == AIR_AND ? 0x23u : v->op == AIR_OR ? 0x0bu : 0x33u;
              if (mo.is_rip) {
                unsigned site = x64_mem_alu_rip(s, mop, wide, dst);
                if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
                return 0;
              } else {
                x64_mem_alu_scaled_disp(s, mop, wide, dst, mo.base_reg, mo.index_reg, mo.scale, mo.disp);
              }
              if ((wide || is_i32) && retarget_vs == UINT32_MAX) zf_val =
                  (int)i;
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else x64_store_result_gpr(s, a, L, i, dst);
              break;
            }
          }
          /* ADD/SUB and bitwise operations commute with low-word truncation.
         * Never publish dword flags as a test of the original qword. */
          unsigned z_idx = UINT_MAX;
          if (wide && combine_zext32 && v->op != AIR_MUL &&
            x64_adjacent_zext32(f, a, L, b, i, &z_idx)) {
            wide = 0;
            zext32_at = z_idx;
          }
          int commutes = v->op != AIR_SUB;
          unsigned op_lhs = v->a, op_rhs = v->b;
          if (commutes && f->v[op_lhs].op == AIR_IMM && f->v[op_rhs].op != AIR_IMM) {
            op_lhs = v->b;
            op_rhs = v->a;
          }
          if (commutes && L->redir_val == op_rhs && f->v[op_lhs].op != AIR_IMM) {
            unsigned t = op_lhs;
            op_lhs = op_rhs;
            op_rhs = t;
          }
          int rhs_is_imm32 = f->v[op_rhs].op == AIR_IMM &&
          (is_i32 || ((int64_t)f->v[op_rhs].imm >= INT32_MIN &&
                      (int64_t)f->v[op_rhs].imm <= INT32_MAX));
#if AIR_COMBINE_AND_ZEXT
        /* AND with a byte/half/word mask is a zero extension: MOVZX (or a
         * 32-bit MOV) is shorter than the imm32 AND, and also covers the
         * 0xffffffff mask that the signed imm32 check rejects. */
          uint64_t and_mask = f->v[op_rhs].op == AIR_IMM
              ? (is_i32
                 ? (f->v[op_rhs].imm & UINT32_MAX) : f->v[op_rhs].imm) : 0;
          int zwidth = v->op != AIR_AND ? 0 : and_mask == 0xff ? 1
          : and_mask == 0xffff ? 2 : and_mask == 0xffffffffu ? 4 : 0;
          if (zwidth) {
            unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, dst);
            x64_zext(s, dst, lhs, zwidth);
          } else
#endif
        if (rhs_is_imm32) {
            unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, dst);
            int32_t imm = is_i32 ? (int32_t)(uint32_t)f->v[op_rhs].imm
            : (int32_t)(int64_t)f->v[op_rhs].imm;
            uint64_t simm = (uint64_t)(int64_t)imm;
            if (v->op == AIR_MUL) {
              if ((imm == 3 || imm == 5 || imm == 9) && (lhs & 7u) != 4u &&
                x64_lea_available()) {
                unsigned scale = imm == 3 ? 1u : imm == 5 ? 2u : 3u;
                x64_lea_mul_359(s, dst, lhs, scale, wide);
              } else {
                x64_imul_imm(s, dst, lhs, imm, wide);
              }
            } else if (v->op == AIR_ADD &&
                     air_x64_target_x64_add_imm_lea(simm) &&
                     x64_lea_available() && x64_cost_lea_displacement(dst, lhs)) {
              x64_lea_disp_width(s, dst, lhs, imm, wide);
              if (f->v[op_lhs].op != AIR_IMM) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
              }
            } else if (v->op == AIR_SUB &&
                     air_x64_target_x64_sub_imm_lea(simm) &&
                     x64_lea_available() && x64_cost_lea_displacement(dst, lhs)) {
              x64_lea_disp_width(s, dst, lhs, -imm, wide);
              if (f->v[op_lhs].op != AIR_IMM) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
              }
            } else {
              x64_mov(s, dst, lhs);
              unsigned ext = v->op == AIR_ADD ? 0u : v->op == AIR_OR ? 1u
              : v->op == AIR_AND ? 4u : v->op == AIR_SUB ? 5u : 6u;
              x64_alu_imm_width(s, ext, dst, imm, wide);
              if (sets_zf) zf_val = (int)i;
            }
          } else if (commutes && f->v[op_rhs].op == AIR_IMM &&
                   L->redir_val != op_lhs &&
                   x64_reg_at(a, op_lhs, s->value_pos) >= 0 &&
                   x64_reg_at(a, op_lhs, s->value_pos) != (int)dst) {
            /* Materialize wide immediate directly into dst and fold lhs as rhs,
           * eliminating the extra `mov dst, lhs` copy (e.g. magic multiply). */
            unsigned lhs = (unsigned)x64_reg_at(a, op_lhs, s->value_pos);
            uint64_t imm = f->v[op_rhs].imm;
            if (is_i32) imm &= UINT32_MAX;
            x64_imm(s, dst, imm);
            unsigned op = v->op == AIR_ADD ? 0x03u : v->op == AIR_MUL ? 0xaf0fu
            : v->op == AIR_AND ? 0x23u : v->op == AIR_OR ? 0x0bu : 0x33u;
            x64_rr_width(s, op, dst, lhs, wide);
            if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
          } else if (v->op == AIR_SUB && f->v[op_lhs].op == AIR_IMM &&
                   !f->v[op_lhs].symbol_kind &&
                   (f->v[op_lhs].imm & air_width_mask(is_i32 ? 32u : 64u)) ==
                       air_width_mask(is_i32 ? 32u : 64u)) {
            /* (-1) - x == ~x bit-exact in two's complement; shorter than mov $-1; sub. */
            unsigned rhs = x64_read_gpr(s, f, a, L, op_rhs, dst);
            x64_mov(s, dst, rhs);
            x64_not_width(s, dst, wide);
          } else {
            int slr = -1, slsp = -1, srr = -1, srsp = -1;
            if (v->op != AIR_MUL && !L->leaf_noframe) {
              x64_selected_home(s, a, L, op_lhs, 0, &slr, &slsp);
              x64_selected_home(s, a, L, op_rhs, 0, &srr, &srsp);
              if (commutes && slr < 0 && slsp >= 0 && srr >= 0 && f->v[op_lhs].op != AIR_IMM) {
                unsigned t = op_lhs;
                op_lhs = op_rhs;
                op_rhs = t;
                int tr = slr;
                slr = srr;
                srr = tr;
                int tsp = slsp;
                slsp = srsp;
                srsp = tsp;
              }
            }
            if (v->op != AIR_MUL && !L->leaf_noframe &&
              srr < 0 && srsp >= 0 && f->v[op_rhs].op != AIR_IMM) {
              unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, dst);
              unsigned mop = v->op == AIR_ADD ? 0x03u : v->op == AIR_SUB ? 0x2bu
              : v->op == AIR_AND ? 0x23u : v->op == AIR_OR ? 0x0bu : 0x33u;
              x64_mov(s, dst, lhs);
              x64_mem_alu_scaled_disp(s, mop, wide, dst, 5 /* rbp */, -1, 0, x64_spill_disp(L, srsp));
              if (sets_zf) zf_val = (int)i;
            } else {
              unsigned lhs_scratch = dst;
              if (x64_reg_at(a,op_rhs,s->value_pos) == (int)dst ||
              (L->redir_val == op_rhs && L->redir_reg == dst))
              lhs_scratch = commutes ? L->tmp1 : L->tmp2;
              unsigned lhs = x64_read_gpr(s, f, a, L, op_lhs, lhs_scratch);
              unsigned rhs = x64_read_gpr(s, f, a, L, op_rhs, L->tmp1);
              unsigned op = v->op == AIR_ADD ? 0x03u : v->op == AIR_SUB ? 0x2bu
              : v->op == AIR_MUL ? 0xaf0fu : v->op == AIR_AND ? 0x23u
              : v->op == AIR_OR ? 0x0bu : 0x33u;
              if (v->op == AIR_ADD &&
              (is_i32 || air_x64_target_x64_add_reg_lea(air_int_width(v->type))) &&
              x64_lea_available() && x64_cost_lea_sum(dst, lhs, rhs)) {
                x64_lea_sum_width(s, dst, lhs, rhs, wide);
              } else if (dst == rhs && dst != lhs) {
                if (commutes) {
                  x64_rr_width(s, op, dst, lhs, wide);
                  if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
                } else {
                  x64_mov(s, L->tmp1, rhs);
                  x64_mov(s, dst, lhs);
                  x64_rr_width(s, op, dst, L->tmp1, wide);
                  if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
                }
              } else {
                x64_mov(s, dst, lhs);
                x64_rr_width(s, op, dst, rhs, wide);
                if (v->op != AIR_MUL && sets_zf) zf_val = (int)i;
              }
            }
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_SDIV : case AIR_UDIV : {
          int is_i32 = air_int_width(v->type) == 32;
          unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
          unsigned div_r = x64_stage_word_pair(s, lhs, rhs, L->tmp2,
                                            AIR_X64_WORD_DIV_LOW_GPR,
                                            AIR_X64_WORD_DIV_HIGH_GPR);
          if (v->op == AIR_SDIV) {
            if (is_i32) {
              /* Sign-extend both 32-bit operands into 64-bit idiv so INT32_MIN / -1
             * wraps cleanly without hardware #DE trap. */
              x64_sext(s, AIR_X64_WORD_DIV_LOW_GPR, AIR_X64_WORD_DIV_LOW_GPR, 4);
              x64_sext(s, L->tmp2, div_r, 4);
              div_r = L->tmp2;
            }
            x64_cqo(s);
            x64_idiv(s, div_r);
          } else {
            x64_zero(s, AIR_X64_WORD_DIV_HIGH_GPR);
            x64_div_width(s, div_r, !is_i32);
          }
          x64_store_result_gpr(s, a, L, i, AIR_X64_WORD_DIV_QUOTIENT_GPR);
          break;
        }
        case AIR_UMULHI : case AIR_SMOD : case AIR_UMOD : {
          int is_i32 = air_int_width(v->type) == 32;
          unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
          unsigned div_r = x64_stage_word_pair(s, lhs, rhs, L->tmp2, 0 /* rax */, 2 /* rdx */);
          if (v->op == AIR_UMULHI) {
            x64_mul_wide(s, div_r);
          } else if (v->op == AIR_SMOD) {
            if (is_i32) {
              x64_sext(s, 0 /* rax */, 0 /* rax */, 4);
              x64_sext(s, L->tmp2, div_r, 4);
              div_r = L->tmp2;
            }
            x64_cqo(s);
            x64_idiv(s, div_r);
          } else {
            x64_zero(s, 2 /* rdx */);
            x64_div_width(s, div_r, !is_i32);
          }
          x64_store_result_gpr(s, a, L, i, 2 /* rdx */);
          break;
        }
        case AIR_SHL : case AIR_SHR : case AIR_SAR : {
          unsigned vset_r = 0;
          unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
          int alu_redir = (retarget_vs == UINT32_MAX && f->v[v->b].op == AIR_IMM
                           &&
                           x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r));
          unsigned dst = (retarget_vs != UINT32_MAX || alu_redir) ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          unsigned ext = v->op == AIR_SHL ? 4u : v->op == AIR_SHR ? 5u : 7u;
          int is_i32 = air_int_width(v->type) == 32;
          if (f->v[v->b].op == AIR_IMM) {
            unsigned lhs = x64_read_gpr(s, f, a, L, v->a, dst);
            x64_mov(s, dst, lhs);
            /* A narrower shift masks its count modulo 32. Right shifts
           * can also bring high bits into the low word. */
            unsigned count = (unsigned)f->v[v->b].imm &(is_i32 ? 31u : 63u);
            unsigned z_idx = UINT_MAX;
            int narrow = is_i32 ||
            (!is_i32 && v->op == AIR_SHR && count < 32 &&
                x64_val_phys_zext(f, sc->var_zext, v->a, 4)) ||
            (combine_zext32 && v->op == AIR_SHL && count && count < 32 &&
                x64_adjacent_zext32(f, a, L, b, i, &z_idx));
            if (!is_i32 && z_idx != UINT_MAX) zext32_at = z_idx;
            x64_shift_imm_width(s, ext, dst, (uint8_t)count, !narrow);
          } else if (f->target_features & AIR_FEATURE_BMI2) {
            unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
            unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
            x64_shift_bmi2(s, v->op, dst, lhs, rhs, !is_i32);
          } else {
            unsigned work = (dst == 1 /* rcx */) ? L->tmp0 : dst;
            unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
            unsigned lhs_scratch = (work != rhs && work != 1) ? work : L->tmp0;
            unsigned lhs = x64_read_gpr(s, f, a, L, v->a, lhs_scratch);
            if (work == rhs && work != lhs) {
              x64_mov(s, L->tmp1, rhs);
              rhs = L->tmp1;
            }
            x64_mov(s, work, lhs);
            x64_mov(s, 1 /* rcx */, rhs);
            x64_shift_cl_width(s, ext, work, !is_i32);
            if (work != dst) x64_mov(s, dst, work);
          }
          if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
          else if (alu_redir) {
            L->redir_val = i;
            L->redir_reg = dst;
          }
          else x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_ICMP : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          X64MemOpnd mo;
          AirCc eff_cc = (AirCc)v->aux;
          unsigned x86_cc = 0;
          int has_x86_cc = 0;
          if (x64_try_fold_mem_alu_ex(f, a, L, b, k, i, fused_cmp,
                                    sc->var_zext, sc->var_sext, &mo)) {
            if (mo.is_imm) {
              x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp,
                            mo.width, mo.imm);
            } else if (mo.is_rip) {
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
              unsigned site = x64_cmp_rip_reg(s, mo.width, mo.mem_lhs, lhs);
              if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
              return 0;
            } else {
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
              x64_cmp_mem_reg(s, mo.width, mo.mem_lhs, lhs,
                            mo.base_reg, mo.index_reg, mo.scale, mo.disp);
            }
            if (mo.cc_override) eff_cc = (AirCc)(mo.cc_override - 1u);
          } else if (prev_cmp >= 0 &&
                   f->v[prev_cmp].a == v->a && f->v[prev_cmp].b == v->b) {
            /* EFLAGS already holds CMP(v->a, v->b) from the immediately preceding
           * AIR_ICMP (SETcc + MOVZX + MOV do not modify flags). */
            cmp_val = prev_cmp;
          } else if (x64_cmp_matches_flags(f, v, prev_zf, &x86_cc)) {
            has_x86_cc = 1;
          } else {
            int narrowed = 0;
            eff_cc = x64_cmp_value_ex(s, f, a, L, sc->var_zext, v, &narrowed);
            if (!narrowed) cmp_val = (int)i;
          }
          unsigned final_cc = has_x86_cc ? x86_cc : x64_cc_from_air(eff_cc);
          if (flags_copy >= 0 && i == b->result) {
            flags_copy_cc = final_cc + 1u;
            break;
          }
          if (low_sinks.cmp8 && a->reg[i]>=0 && (low_sinks.cmp8&x64_block_use_bit(b,i)))
          x64_setcc_byte(s, final_cc, dst);
          else x64_setcc(s, final_cc, dst);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_SELECT : {
          if (i == fp_choice) {
            const AirValue *cmp = f->v + v->a;
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp1;
            unsigned tv = (unsigned)x64_reg_at(a,v->b,i),
                fv = (unsigned)x64_reg_at(a,v->c,i);
            unsigned mask = x64_xmm_tmp0, single = v->type == AIR_F32;
            int lt = (cmp->aux == AIR_CC_SLT) == (cmp->a == v->b);
            x64_vex128_sib_w(s, mask, tv, fv, 0, single ? 2 : 3, 1, 0);
            x64_put(s, 0xc2, 1);
            x64_put(s, x64_modrm(mask,fv), 1);
            x64_put(s, lt ? 17 : 30, 1);
            x64_vex128_sib_w(s, dst, fv, tv, 0, 1, 3, 0);
            x64_put(s, single ? 0x4a : 0x4b, 1);
            x64_put(s, x64_modrm(dst,tv), 1);
            x64_put(s, mask << 4, 1);
            x64_store_result_xmm(s, a, L, i, dst);
            break;
          }
          int fused = a->spill[v->a] == AIR_CMP_SELECT_FUSED;
          unsigned cond = fused ? 0 : x64_read_gpr(s, f, a, L, v->a, L->tmp2);
          if (air_is_xmm_type(v->type)) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            unsigned tv = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
            unsigned fv = x64_read_xmm(s, f, a, L, v->c, x64_xmm_tmp1);
            /* Guaranteed branchless scalar FP select via movq/cmovne/movq.
           * Preserves exact bit patterns (including -0.0 and NaN payloads)
           * and works on baseline SSE2 without emitting a conditional jump. */
            x64_movq_f2i(s, L->tmp0, tv, f->use_avx);
            x64_movq_f2i(s, L->tmp1, fv, f->use_avx);
            x64_test_rr(s, cond, cond);
            x64_cmovcc(s, 0x5u /* ne */, L->tmp1, L->tmp0);
            x64_movq_i2f(s, dst, L->tmp1, f->use_avx);
            x64_store_result_xmm(s, a, L, i, dst);
          } else {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
            unsigned cc = 0x5u; /* ne for a materialized boolean */
            int shared_flags = 0;
            if (fused) {
              const AirValue *cmp = &f->v[v->a];
              AirCc eff_cc = (AirCc)cmp->aux;
              if (!(prev_cmp >= 0 &&
                  f->v[prev_cmp].a == cmp->a && f->v[prev_cmp].b == cmp->b)) {
                int narrowed = 0;
                eff_cc = x64_cmp_value_ex(s, f, a, L, sc->var_zext, cmp, &narrowed);
                shared_flags = !narrowed && eff_cc == (AirCc)cmp->aux
                    && fused_cmp == (int)v->a;
              }
              cc = x64_cc_from_air(eff_cc);
            }
            int cwide = air_int_width(f->v[v->a].type) != 32;
            int rwide = air_int_width(v->type) != 32;
            int reuse_zf = (!fused && (int)v->a == prev_zf);
            if (!v->aux && (f->x64_opt_flags & AIR_X64_OPT_CMOV_COST) &&
              x64_select_use_branch(f, k, v)) {
              if (!fused && !reuse_zf) x64_test_rr_width(s, cond, cond, cwide);
              unsigned jskip = x64_jcc_rel32(s, cc ^ 1);
              unsigned tv = x64_read_select_arm(s, f, a, L, v->b, L->tmp0, 0);
              if (dst != tv) x64_mov(s, dst, tv);
              unsigned jend = x64_jmp_rel32(s);
              x64_patch_rel32(s, jskip, (int32_t)(s->len - (jskip + 4)));
              unsigned fv = x64_read_select_arm(s, f, a, L, v->c, L->tmp1, 0);
              if (dst != fv) x64_mov(s, dst, fv);
              x64_patch_rel32(s, jend, (int32_t)(s->len - (jend + 4)));
            } else {
              int keep_flags = fused || reuse_zf;
              unsigned tv = x64_read_select_arm(s, f, a, L, v->b, L->tmp0, keep_flags);
              unsigned fv_scratch = (dst != tv && (keep_flags
                  || dst != cond)) ? dst : L->tmp1;
              unsigned fv = x64_read_select_arm(s, f, a, L, v->c, fv_scratch, keep_flags);
              if (!keep_flags) x64_test_rr_width(s, cond, cond, cwide);
              if (dst == tv && dst != fv) {
                x64_cmovcc_width(s, cc ^ 1, dst, fv, rwide);
              } else {
                if (dst != fv) x64_mov(s, dst, fv);
                x64_cmovcc_width(s, cc, dst, tv, rwide);
              }
              /* i32 CMOV and its register/spill moves preserve EFLAGS.
             * The next live operation or emitted edge move invalidates the
             * cached compare; the terminal emitter otherwise reuses it. */
              if (shared_flags) cmp_val = (int)v->a;
            }
            x64_store_result_gpr(s, a, L, i, dst);
          }
          break;
        }
        case AIR_FADD : case AIR_FSUB : case AIR_FMUL : case AIR_FDIV : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned op = v->op == AIR_FADD ? 0x58u : v->op == AIR_FSUB ? 0x5cu
          : v->op == AIR_FMUL ? 0x59u : 0x5eu;
          int single = v->type == AIR_F32;
          int lhs_non_nan_imm = L->scalar_fp_mem && (v->op == AIR_FADD
              || v->op == AIR_FMUL) &&
          i != scalar_mem_at && f->v[v->a].op == AIR_IMM
              && f->v[v->b].op != AIR_IMM &&
          (single ? ((f->v[v->a].imm & 0x7fffffffu) <= 0x7f800000u)
              : ((f->v[v->a].imm & 0x7fffffffffffffffULL)
                 <= 0x7ff0000000000000ULL));
          if (lhs_non_nan_imm) {
            unsigned rhs_as_lhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
            if (x64_fp_literal(s, &fp_pool, f, a, v->a, op, dst, rhs_as_lhs, single)) {
              x64_store_result_xmm(s, a, L, i, dst);
              break;
            }
          }
          unsigned lhs = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
          if (L->scalar_fp_mem && (i == scalar_mem_at ||
            x64_scalar_spill_rhs(f, a, L, i, v->b, &scalar_mem))) {
            x64_scalar_op_mem(s, op, dst, lhs, scalar_mem.base_reg, scalar_mem.index_reg,
                            scalar_mem.scale, scalar_mem.disp, single);
          } else if (!L->scalar_fp_mem || !x64_fp_literal(s, &fp_pool, f, a, v->b, op,
                                                        dst, lhs, single)) {
            unsigned rhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp1);
            if (!s->use_vex_sse && dst == rhs && dst != lhs) {
              x64_movapd(s, x64_xmm_tmp1, rhs);
              rhs = x64_xmm_tmp1;
            }
            x64_scalar_binary(s, op, dst, lhs, rhs, single);
          }
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_FMA : {
          /* Reserve the accumulator independently of RA output aliases. A
           third spilled source stays in its own home, and a literal uses
           the private frame cell, so no third scratch XMM is required. */
          const unsigned dst = x64_xmm_tmp0;
          unsigned lhs = x64_read_xmm(s, f, a, L, v->a, dst);
          x64_movapd(s, dst, lhs);
          unsigned rhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp1);
          int add = x64_reg_at(a,v->c,s->value_pos);
          int32_t add_disp = 0;
          if (add < 0) {
            if (f->v[v->c].op == AIR_IMM) {
              add_disp = L->fma_lit_disp;
              x64_imm(s, L->tmp0, f->v[v->c].imm);
              x64_store_mem(s, 5 /* rbp */, add_disp, L->tmp0, 8);
            } else {
              add_disp = x64_spill_disp(L,x64_spill_at(a,v->c,s->value_pos));
            }
          }
          x64_fmadd213(s, dst, rhs, add, add_disp, v->type == AIR_F32);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_FNEG : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned src = x64_read_xmm(s, f, a, L, v->a, dst);
          x64_movapd(s, dst, src);
          x64_imm(s, L->tmp0, v->type == AIR_F32 ? 0x80000000ULL : 0x8000000000000000ULL);
          x64_movq_i2f(s, x64_xmm_tmp1, L->tmp0, f->use_avx);
          x64_pd_op(s, 0x57, dst, x64_xmm_tmp1); /* xorpd */
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_FABS : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned src = x64_read_xmm(s, f, a, L, v->a, dst);
          x64_movapd(s, dst, src);
          x64_imm(s, L->tmp0, v->type == AIR_F32 ? 0x7fffffffULL : 0x7fffffffffffffffULL);
          x64_movq_i2f(s, x64_xmm_tmp1, L->tmp0, f->use_avx);
          x64_pd_op(s, 0x54, dst, x64_xmm_tmp1); /* andpd */
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_FSQRT : case AIR_FCONVERT : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          x64_scalar_unary(s, f, a, L, i, dst, v->op == AIR_FSQRT ? 0x51 : 0x5a,
                         f->v[v->a].type == AIR_F32, i == scalar_mem_at, &scalar_mem);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_FCMP : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          AirCc cc = (AirCc)v->aux;
          int swap = x64_fcmp_swapped(cc), single = f->v[v->a].type == AIR_F32;
          /* Match a single-use comparison selecting its own operands. Use
         * a quiet ordered compare and bitwise blend: MINSS/MAXSS can set
         * invalid on a quiet NaN. Ties and unordered select the false bits. */
          if (s->use_vex_sse && (cc == AIR_CC_SLT || cc == AIR_CC_SGT)) {
            unsigned j = i + 1;
            while (j < b->end && !a->last[j]) ++j;
            if (j < b->end && a->last[i] == j + 1 && f->v[j].op == AIR_SELECT &&
              f->v[j].a == i && f->v[j].type == f->v[v->a].type &&
              x64_reg_at(a,v->a,j) >= 0 && x64_reg_at(a,v->b,j) >= 0) {
              const AirValue *sel = f->v + j;
              if ((sel->b == v->a && sel->c == v->b) ||
                (sel->b == v->b && sel->c == v->a)) {
                fp_choice = j;
                break;
              }
            }
          }
          unsigned src = swap ? v->a : v->b;
          if (L->scalar_fp_mem && (i == scalar_mem_at ||
            x64_scalar_spill_rhs(f, a, L, i, src, &scalar_mem))) {
            unsigned r = x64_read_xmm(s, f, a, L, swap ? v->b : v->a,
                                    swap ? x64_xmm_tmp1 : x64_xmm_tmp0);
            x64_scalar_op_mem(s, 0x2e, r, r, scalar_mem.base_reg, scalar_mem.index_reg,
                            scalar_mem.scale, scalar_mem.disp, single);
          } else if (!L->scalar_fp_mem || f->v[src].op != AIR_IMM ||
                   x64_reg_at(a, swap ? v->b : v->a, i) < 0 ||
                   !x64_fp_literal(s, &fp_pool, f, a, src, 0x2e,
                                   (unsigned)x64_reg_at(a, swap ? v->b : v->a, i), 0, single)) {
            unsigned lhs = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
            unsigned rhs = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp1);
            x64_ucomis(s, swap ? rhs : lhs, swap ? lhs : rhs, single);
          }
          /* Ordered relations are already normalized to UCOMIS above
         * (swap operands for < and <=). CF=ZF=1 on unordered, so both
         * JA and JAE reject NaNs. Keep equality's separate parity test. */
          if (b->exit == AIR_JNZ && b->result == i &&
            cc >= AIR_CC_SLT && cc <= AIR_CC_SGE) {
            unsigned j = i + 1;
            while (j < b->end && !a->last[j] && !x64_has_seg_move_at(f,a,j)) ++j;
            if (j == b->end) {
              fp_branch_cc = (cc == AIR_CC_SLT || cc == AIR_CC_SGT) ? 7u : 3u;
              break;
            }
          }
          x64_fcmp_result(s, cc, dst, L->tmp1);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_I2F : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          int wide = air_int_width(f->v[v->a].type) != 32;
          x64_cvtsi2scalar_width(s, dst, src, v->type == AIR_F32, wide);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_U2F : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          int single = v->type == AIR_F32;
          if (air_int_width(f->v[v->a].type) == 32) {
            if (!x64_val_already_zext(f, v->a, 4)) {
              x64_zext(s, L->tmp0, src, 4);
              src = L->tmp0;
            }
            x64_cvtsi2scalar_width(s, dst, src, single, 1);
            x64_store_result_xmm(s, a, L, i, dst);
            break;
          }
          if (x64_value_nonneg_u64(f, v->a)) {
            x64_cvtsi2scalar(s, dst, src, single);
            x64_store_result_xmm(s, a, L, i, dst);
            break;
          }
          x64_test_rr(s, src, src);
          unsigned nonnegative = x64_jcc_rel32(s, 9 /* jns */);
          /* For values with bit 63 set, halve with a sticky low bit before
         * converting and doubling to avoid double rounding in both F32 and F64. */
          x64_mov(s, L->tmp1, src);
          x64_shift_imm(s, 5 /* shr */, L->tmp1, 1);
          x64_mov(s, L->tmp0, src);
          x64_alu_imm32(s, 4 /* and */, L->tmp0, 1);
          x64_rr(s, 0x0b, L->tmp1, L->tmp0);
          x64_cvtsi2scalar(s, dst, L->tmp1, single);
          x64_scalar_op(s, 0x58, dst, dst, single);
          unsigned done = x64_jmp_rel32(s);
          x64_patch_rel32(s, nonnegative, (int32_t)(s->len-(nonnegative+4)));
          x64_cvtsi2scalar(s, dst, src, single);
          x64_patch_rel32(s, done, (int32_t)(s->len-(done+4)));
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_F2I :
        case AIR_F2U : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src;
          if (f->v[v->a].type == AIR_F32) {
            src = x64_xmm_tmp0;
            x64_scalar_unary(s, f, a, L, i, src, 0x5a, 1, i == scalar_mem_at, &scalar_mem);
          } else {
            src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
          }
          unsigned tmp_x = (src == x64_xmm_tmp0) ? x64_xmm_tmp1 : x64_xmm_tmp0;
          x64_emit_f2i_sat(s, dst, src, L->tmp1, tmp_x, v->op == AIR_F2U, f->use_avx);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_BITCAST_I2F : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned src = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          x64_movq_i2f(s, dst, src, f->use_avx);
          x64_store_result_xmm(s, a, L, i, dst);
          break;
        }
        case AIR_BITCAST_F2I : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
          x64_movq_f2i(s, dst, src, f->use_avx);
          if (f->v[v->a].type == AIR_F32) x64_zero_extend32(s, dst);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_LOAD : {
          int is_f64 = (v->aux >> 5) & 1;
          unsigned vset_r = 0;
          unsigned retarget_vs = !is_f64
              ? x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r)
          : UINT32_MAX;
          int disp_hit = 0;
          int alu_redir = 0;
          unsigned ld_dst = retarget_vs != UINT32_MAX ? vset_r
          : (a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0);
          int home = x64_promoted_frame_reg(f, L, v->a);
          if (home >= 0) {
            x64_mov(s, ld_dst, (unsigned)home);
            if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
            else x64_store_result_gpr(s, a, L, i, ld_dst);
            break;
          }
          int width = v->aux & 0xf;
          int is_signed = (v->aux >> 4) & 1;
          uint64_t load_bit = (low_sinks.load8 | low_sinks.load16
              | low_sinks.load32) ? x64_block_use_bit(b,i) : 0;
          int byte_low = a->reg[i] >= 0 && (low_sinks.load8&load_bit) != 0;
          if ((low_sinks.load8|low_sinks.load16|low_sinks.load32)&load_bit) is_signed =
              0;
          if (!is_f64 && !byte_low && retarget_vs == UINT32_MAX &&
            disp_ov_zext == UINT32_MAX && disp_ov_shr == UINT32_MAX &&
            disp_ov_vset == UINT32_MAX) {
            unsigned z_i = 0, s_i = 0, vs_i = 0, vr_i = 0;
            if (x64_dispatch_unpack_vset(s, f, a, L, b, i, flags_copy, &z_i, &s_i, &vs_i, &vr_i)) {
              disp_hit = 1;
              disp_ov_zext = z_i;
              disp_ov_shr = s_i;
              disp_ov_vset = vs_i;
              disp_ov_reg = vr_i;
              ld_dst = vr_i;
            }
          }
          if (!is_f64 && !byte_low && retarget_vs == UINT32_MAX && !disp_hit &&
            x64_alu_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r)) {
            alu_redir = 1;
            ld_dst = vset_r;
          }
          if (!is_f64) {
            int rdata = 0;
            int64_t rextra = 0;
            if (x64_rip_data_is_direct(f, a, L, b, i, NULL, &rdata, &rextra)) {
              unsigned site = x64_load_rip(s, ld_dst, width, byte_low ? 0 : is_signed);
              if (!x64_record_blob_ref(off, site, rdata, rextra, 0)) return 0;
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else if (alu_redir) {
                L->redir_val = i;
                L->redir_reg = ld_dst;
              }
              else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
              break;
            }
          }
          const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
          if (ap && !ap->is_lea) {
            int32_t disp = ap->disp;
            unsigned base;
            int literal = 0;
            uint64_t bits = 0;
            if (ap->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
              if (fd < INT32_MIN || fd > INT32_MAX) return 0;
              base = 5 /* rbp */;
              disp = (int32_t)fd;
            } else {
              literal = !f->nasms && ap->base < f->nv
                  && f->v[ap->base].op == AIR_IMM;
              bits = literal ? f->v[ap->base].imm : 0;
              base = literal && base_end == s->len && base_literal == bits
                  ? L->tmp1
              : x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
            }
            if (ap->index == X64_ADDR_NONE) {
              if (is_f64) {
                unsigned xdst = a->reg[i] >= 0
                    ? (unsigned)a->reg[i] : x64_xmm_tmp0;
                x64_scalar_load(s, xdst, base, disp, v->type == AIR_F32);
                x64_store_result_xmm(s, a, L, i, xdst);
              } else {
                if (base == 5 && !L->leaf_noframe && width == 8 && !byte_low && !air_mem_is_volatile(v) &&
                  L->rbp_cache && s->len == L->rbp_cache->end && disp == L->rbp_cache->disp) {
                  unsigned cached = L->rbp_cache->reg;
                  x64_mov(s, ld_dst, cached);
                  if (ld_dst != cached) L->rbp_cache->end = UINT_MAX;
                } else {
                  unsigned pre_len = s->len;
                  if (byte_low) x64_load_byte_low(s,ld_dst,base,disp);
                  else x64_load_mem(s, ld_dst, base, disp, width, is_signed);
                  if (base == 5 && !L->leaf_noframe && width == 8 && !byte_low && L->rbp_cache &&
                    pre_len == L->rbp_cache->end &&
                    ld_dst != L->rbp_cache->reg && disp != L->rbp_cache->disp)
                  L->rbp_cache->end = s->len;
                }
                if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
                else if (alu_redir) {
                  L->redir_val = i;
                  L->redir_reg = ld_dst;
                }
                else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
              }
            } else {
              unsigned idx = (ap->index == ap->base)
                  ? base
              : x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
              if (is_f64) {
                unsigned xdst = a->reg[i] >= 0
                    ? (unsigned)a->reg[i] : x64_xmm_tmp0;
                x64_scalar_load_scaled_disp(s, xdst, base, idx, ap->scale, disp, v->type == AIR_F32);
                x64_store_result_xmm(s, a, L, i, xdst);
              } else {
                if (byte_low) x64_load_byte_low_scaled(s,ld_dst,base,idx,ap->scale,disp);
                else x64_load_scaled_disp(s, ld_dst, base, idx, ap->scale, width, is_signed, disp);
                if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
                else if (alu_redir) {
                  L->redir_val = i;
                  L->redir_reg = ld_dst;
                }
                else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
              }
            }
            base_end = literal ? s->len : UINT_MAX;
            base_literal = bits;
            break;
          }
          /* Fold [rbp + disp] when addr is AIR_FRAME_ADDR */
          int folded = (f->v[v->a].op == AIR_FRAME_ADDR);
          int64_t fdisp = folded
              ? (int64_t)L->frame_base_disp +(int64_t)f->v[v->a].imm : 0;
          if (folded && fdisp >= INT32_MIN && fdisp <= INT32_MAX) {
            if (is_f64) {
              unsigned dst = a->reg[i] >= 0
                  ? (unsigned)a->reg[i] : x64_xmm_tmp0;
              x64_scalar_load(s, dst, 5 /* rbp */, (int32_t)fdisp, v->type == AIR_F32);
              x64_store_result_xmm(s, a, L, i, dst);
            } else {
              int32_t fd32 = (int32_t)fdisp;
              if (!L->leaf_noframe && width == 8 && !byte_low && !air_mem_is_volatile(v) &&
                L->rbp_cache && s->len == L->rbp_cache->end && fd32 == L->rbp_cache->disp) {
                unsigned cached = L->rbp_cache->reg;
                x64_mov(s, ld_dst, cached);
                if (ld_dst != cached) L->rbp_cache->end = UINT_MAX;
              } else {
                unsigned pre_len = s->len;
                if (byte_low) x64_load_byte_low(s,ld_dst,5,fd32);
                else x64_load_mem(s, ld_dst, 5 /* rbp */, fd32, width, is_signed);
                if (!L->leaf_noframe && width == 8 && !byte_low && L->rbp_cache &&
                  pre_len == L->rbp_cache->end &&
                  ld_dst != L->rbp_cache->reg && fd32 != L->rbp_cache->disp)
                L->rbp_cache->end = s->len;
              }
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else if (alu_redir) {
                L->redir_val = i;
                L->redir_reg = ld_dst;
              }
              else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
            }
          } else {
            unsigned addr = L->tmp1;
            int32_t disp = 0;
            if (a->spill[v->a] == AIR_FRAME_FOLDED)
            x64_frame_address(s, addr, fdisp);
            else
            addr = x64_read_gpr(s, f, a, L, v->a, addr);
            if (is_f64) {
              unsigned dst = a->reg[i] >= 0
                  ? (unsigned)a->reg[i] : x64_xmm_tmp0;
              x64_scalar_load(s, dst, addr, disp, v->type == AIR_F32);
              x64_store_result_xmm(s, a, L, i, dst);
            } else {
              if (byte_low) x64_load_byte_low(s,ld_dst,addr,disp);
              else x64_load_mem(s, ld_dst, addr, disp, width, is_signed);
              if (retarget_vs != UINT32_MAX) skip_vset_id = retarget_vs;
              else if (alu_redir) {
                L->redir_val = i;
                L->redir_reg = ld_dst;
              }
              else if (!disp_hit) x64_store_result_gpr(s, a, L, i, ld_dst);
            }
          }
          break;
        }
        case AIR_STORE : {
          if (active_rmw_valid && i == active_rmw.st_id) {
            if (active_rmw.alu_op == 0 && (active_rmw.imm == 1 || active_rmw.imm == -1)) {
              x64_inc_dec_mem(s, active_rmw.imm == -1, active_rmw.base_reg,
                            active_rmw.index_reg, active_rmw.scale,
                            active_rmw.disp, active_rmw.width);
            } else {
              x64_alu_mem_imm32_ex(s, active_rmw.alu_op, active_rmw.base_reg,
                                 active_rmw.index_reg, active_rmw.scale,
                                 active_rmw.disp, active_rmw.imm, active_rmw.width);
            }
            if (active_rmw.sets_zf) zf_val = (int)active_rmw.op_id;
            active_rmw_valid = 0;
            break;
          }
          int home = x64_promoted_frame_reg(f, L, v->a);
          if (home >= 0) {
            unsigned val = x64_read_gpr(s, f, a, L, v->b, (unsigned)home);
            x64_mov(s, (unsigned)home, val);
            break;
          }
          int width = v->aux & 0xf;
          int is_f64 = (v->aux >> 5) & 1;
          if (!is_f64 && !air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
            v->b >= b->start && v->b < i) {
            unsigned src_id = v->b;
            if (f->v[src_id].op == AIR_COPY && f->v[src_id].a >= b->start &&
              f->v[src_id].a < src_id)
            src_id = f->v[src_id].a;
            if (f->v[src_id].op == AIR_VGET && f->v[src_id].imm < f->nvars) {
              unsigned vid = (unsigned)f->v[src_id].imm;
              for (unsigned j = src_id; j > b->start; j--) {
                const AirValue *u = &f->v[j - 1u];
                if (u->op == AIR_VSET && u->imm == vid && !u->aux) {
                  src_id = u->a;
                  break;
                }
                if (u->op == AIR_CALL || u->op == AIR_RAW_ASM) break;
              }
            }
            if (src_id >= b->start && src_id < i && f->v[src_id].op == AIR_LOAD &&
              !air_mem_is_volatile(&f->v[src_id]) && !((unsigned)f->v[src_id].aux & 32u) &&
              ((int)((unsigned)f->v[src_id].aux & 15u)) == width &&
              x64_same_mem_addr_ssa(f, L, b, src_id, i)) {
              int clean = 1;
              for (unsigned j = src_id + 1u; j < i; j++) {
                AirOp uj = f->v[j].op;
                if (uj == AIR_STORE || uj == AIR_V128_STORE || uj == AIR_CALL ||
                  uj == AIR_RAW_ASM || uj == AIR_MEMCPY_SMALL || uj == AIR_MEMSET_SMALL ||
                  uj == AIR_ATOMIC_RMW || uj == AIR_ATOMIC_CAS || uj == AIR_X64_V128_MOVNTDQ) {
                  clean = 0;
                  break;
                }
              }
              if (clean) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
                break;
              }
            }
          }
          if (!is_f64) {
            int rdata = 0;
            int64_t rextra = 0;
            if (x64_rip_data_is_direct(f, a, L, b, i, NULL, &rdata, &rextra)) {
              unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp0);
              unsigned site = x64_store_rip(s, val, width);
              if (!x64_record_blob_ref(off, site, rdata, rextra, 0)) return 0;
              break;
            }
          }
          const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
          if (ap && !ap->is_lea) {
            int32_t disp = ap->disp;
            unsigned base;
            int literal = 0;
            uint64_t bits = 0;
            if (ap->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
              if (fd < INT32_MIN || fd > INT32_MAX) return 0;
              base = 5 /* rbp */;
              disp = (int32_t)fd;
            } else {
              literal = !f->nasms && ap->base < f->nv
                  && f->v[ap->base].op == AIR_IMM;
              bits = literal ? f->v[ap->base].imm : 0;
              base = literal && base_end == s->len && base_literal == bits
                  ? L->tmp1
              : x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
            }
            int idx = -1;
            if (ap->index != X64_ADDR_NONE) {
              idx = (ap->index == ap->base)
                  ? (int)base
              : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
            }
            if (is_f64) {
              int svr, svsp;
              x64_selected_home(s, a, L, v->b, 0, &svr, &svsp);
              if (svr < 0 && x64_spill_is_fp_gpr(svsp)) {
                unsigned sgpr = x64_spill_fp_gpr(svsp);
                int st_w = (f->v[v->b].type == AIR_F32) ? 4 : 8;
                if (idx < 0) x64_store_mem(s, base, disp, sgpr, st_w);
                else x64_store_scaled_disp(s, base, (unsigned)idx, ap->scale, sgpr, st_w, disp);
              } else {
                unsigned xval = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
                if (idx < 0)
                x64_scalar_store(s, base, disp, xval, f->v[v->b].type == AIR_F32);
                else
                x64_scalar_store_scaled_disp(s, base, (unsigned)idx, ap->scale, disp, xval, f->v[v->b].type == AIR_F32);
              }
            } else {
              x64_store_integer_value(s, f, a, L, &store_literal, v->b, base, idx, ap->scale, disp, width);
              if (f->v[v->b].op != AIR_IMM && x64_reg_at(a, v->b, s->value_pos) >= 0 &&
                !literal) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
              }
            }
            base_end = literal ? s->len : UINT_MAX;
            base_literal = bits;
            break;
          }
          int folded = (f->v[v->a].op == AIR_FRAME_ADDR);
          int64_t fdisp = folded
              ? (int64_t)L->frame_base_disp +(int64_t)f->v[v->a].imm : 0;
          if (folded && fdisp >= INT32_MIN && fdisp <= INT32_MAX) {
            if (is_f64) {
              int svr, svsp;
              x64_selected_home(s, a, L, v->b, 0, &svr, &svsp);
              if (svr < 0 && x64_spill_is_fp_gpr(svsp)) {
                x64_store_mem(s, 5 /* rbp */, (int32_t)fdisp, x64_spill_fp_gpr(svsp),
                            f->v[v->b].type == AIR_F32 ? 4 : 8);
              } else {
                unsigned val = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
                x64_scalar_store(s, 5 /* rbp */, (int32_t)fdisp, val, f->v[v->b].type == AIR_F32);
              }
            } else {
              x64_store_integer_value(s, f, a, L, &store_literal, v->b, 5 /* rbp */, -1, 0, (int32_t)fdisp, width);
              if (f->v[v->b].op != AIR_IMM && x64_reg_at(a, v->b, s->value_pos) >= 0) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
              }
            }
          } else {
            unsigned addr = L->tmp1;
            int32_t disp = 0;
            if (a->spill[v->a] == AIR_FRAME_FOLDED)
            x64_frame_address(s, addr, fdisp);
            else
            addr = x64_read_gpr(s, f, a, L, v->a, addr);
            if (is_f64) {
              int svr, svsp;
              x64_selected_home(s, a, L, v->b, 0, &svr, &svsp);
              if (svr < 0 && x64_spill_is_fp_gpr(svsp)) {
                x64_store_mem(s, addr, disp, x64_spill_fp_gpr(svsp),
                            f->v[v->b].type == AIR_F32 ? 4 : 8);
              } else {
                unsigned val = x64_read_xmm(s, f, a, L, v->b, x64_xmm_tmp0);
                x64_scalar_store(s, addr, disp, val, f->v[v->b].type == AIR_F32);
              }
            } else {
              x64_store_integer_value(s, f, a, L, &store_literal, v->b, addr, -1, 0, disp, width);
              if (f->v[v->b].op != AIR_IMM && x64_reg_at(a, v->b, s->value_pos) >= 0 &&
                a->spill[v->a] != AIR_FRAME_FOLDED) {
                zf_val = prev_zf;
                cmp_val = prev_cmp;
              }
            }
          }
          break;
        }
        case AIR_X64_SEG_LOAD : {
          if (!air_x64_segment_mode_valid(v)) return 0;
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          if (i == folded_tpoff_use && v->a == folded_tpoff_id && v->imm == 0) {
            const AirValue *tv = &f->v[folded_tpoff_id];
            unsigned site = x64_fs_tpoff_load(s, dst, v->aux & 15, (v->aux & 16) != 0);
            if (!x64_record_blob_ref(off, site, tv->aux, (int64_t)tv->imm, X64_REF_TPOFF32))
            return 0;
            folded_tpoff_id = folded_tpoff_use = UINT32_MAX;
            x64_store_result_gpr(s, a, L, i, dst);
            break;
          }
          unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          x64_put(s, v->imm ? 0x65 : 0x64, 1);
          x64_load_mem(s, dst, addr, 0, v->aux & 15, (v->aux & 16)!=0);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_X64_SEG_STORE : {
          if (!air_x64_segment_mode_valid(v)) return 0;
          if (i == folded_tpoff_use && v->a == folded_tpoff_id && v->imm == 0) {
            const AirValue *tv = &f->v[folded_tpoff_id];
            unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp0);
            unsigned site = x64_fs_tpoff_store(s, val, v->aux & 15);
            if (!x64_record_blob_ref(off, site, tv->aux, (int64_t)tv->imm, X64_REF_TPOFF32))
            return 0;
            folded_tpoff_id = folded_tpoff_use = UINT32_MAX;
            break;
          }
          unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp0);
          x64_put(s, v->imm ? 0x65 : 0x64, 1);
          x64_store_mem(s, addr, 0, val, v->aux & 15);
          break;
        }
        case AIR_SEG_LOAD : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          x64_seg_load(s, dst, (uint32_t)v->imm, AIR_X64_TLS_FS_SEGMENT);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_X64_ATOMIC_LOAD : {
          if (!air_x64_atomic_mode_valid(v)) return 0;
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp1);
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          /* A naturally aligned MOV supplies AMD64 acquire/SC load ordering
           and remains a mandatory scheduler barrier even when unused. */
          x64_load_mem(s,dst,addr,0,v->aux,0);
          if (a->last[i]!=i+1) x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_ATOMIC_EXCHANGE : {
          unsigned scratch = L->tmp0;
          if (!air_x64_atomic_mode_valid(v) || scratch==L->tmp1 ||
            (L->pinned_mask & ((1u<<scratch)|(1u<<L->tmp1)))) return 0;
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp1);
          if (addr==scratch) return 0; /* The allocator reserves scratch. */
          unsigned src = x64_read_gpr(s,f,a,L,v->b,scratch);
          if (src!=scratch) x64_mov(s,scratch,src);
          x64_atomic_exchange(s,addr,scratch,v->aux);
          if (a->last[i]!=i+1) {
            if (v->aux<4) x64_zext(s,scratch,scratch,v->aux);
            x64_store_result_gpr(s,a,L,i,scratch);
          }
          break;
        }
        case AIR_ATOMIC_CAS : {
          int width = v->aux;
          /* tmp1/tmp2 cannot be RAX: pick_temps puts it first, or
         * excludes it when pinned. Stage all inputs before changing RAX. */
          unsigned addr = L->tmp1, replacement = L->tmp2;
          if (!addr || !replacement || addr==replacement ||
            (L->pinned_mask & ((1u<<addr)|(1u<<replacement)))) {
            s->failed = 1;
            break;
          }
          unsigned p = x64_read_gpr(s,f,a,L,v->a,addr);
          if (p!=addr) x64_mov(s,addr,p);
          unsigned r = x64_read_gpr(s,f,a,L,v->c,replacement);
          if (r!=replacement) x64_mov(s,replacement,r);
          int save_rax = L->tmp0 != 0 || (L->pinned_mask&1);
          if (save_rax) x64_push(s,0);
          unsigned expected = x64_read_gpr(s,f,a,L,v->b,0);
          if (expected) x64_mov(s,0,expected);
          x64_put(s,0xf0,1);
          if (width==2) x64_put(s,0x66,1);
          if (width==1 && replacement>=4 && replacement<8 && addr<8) x64_put(s,0x40,1);
          else x64_put_rex_opt(s,width==8,replacement,0,addr);
          x64_put(s,0x0f,1);
          x64_put(s,width==1?0xb0:0xb1,1);
          x64_mem_disp(s,replacement,addr,0);
          if (width<8) x64_zext(s,addr,0,width);
          else x64_mov(s,addr,0);
          if (save_rax) x64_pop(s,0);
          x64_store_result_gpr(s,a,L,i,addr);
          break;
        }
        case AIR_ATOMIC_RMW : {
          AirRmw rmw = air_rmw_decode(v->aux);
          int width = (int)rmw.bytes;
          AirRmwOp rmw_op = rmw.op;
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp2);
          /* Liveness records i + 1 for the side effect alone; every
         * actual use is strictly later. Retain the same locked ordering. */
          if (a->last[i] == i + 1 && air_rmw_op_valid(rmw_op)) {
            unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
            x64_atomic_rmw_discard(s, addr, val, rmw_op, width);
            break;
          }
          if (rmw_op >= AIR_RMW_AND && addr == 0) {
            x64_mov(s, L->tmp2, addr);
            addr = L->tmp2;
          }
          unsigned val = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          /* The locked cmpxchg loop keeps the expected value in rax, so the
         * address and both scratch registers must be nonzero and mutually
         * distinct. A spilled address lands in tmp2, which previously
         * collided with the value scratch and clobbered the address before
         * the loop even loaded it. The result register is never a scratch
         * and is dead until the final store, so it can hold the address. */
          if (rmw_op >= AIR_RMW_AND && addr == L->tmp2 && dst != 0) {
            x64_mov(s, dst, addr);
            addr = dst;
          }
          unsigned sc1 = 0, sc2 = 0;
          unsigned picks[4] = {L->tmp1, L->tmp2, dst, val};
          for (unsigned j = 0; j < 3; ++j)
          if (picks[j] && picks[j] != addr) {
            sc1 = picks[j];
            break;
          }
          for (unsigned j = 0; j < 4; ++j)
          if (picks[j] && picks[j] != addr && picks[j] != sc1) {
            sc2 = picks[j];
            break;
          }
          if (!sc1 || !sc2) {
            s->failed = 1;
            break;
          }
          x64_atomic_rmw(s, dst, addr, val, sc1, sc2, rmw_op, width);
          if (width < 8) {
            if (rmw.signed_old) x64_sext(s, dst, dst, width);
            else x64_zext(s, dst, dst, width);
          }
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_BITOP : {
          int op = (v->aux >> 1) & 3;
          int locked = v->aux & 1;
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          unsigned bit = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
          x64_atomic_bit(s, dst, addr, bit, op, locked);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_V128_BIN_MEM : {
          static const uint8_t opcode[] = {0xdb, 0xeb, 0xef}; /* pand, por, pxor */
          unsigned dst = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          unsigned lhs = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
          unsigned rhs = x64_read_gpr(s, f, a, L, v->c, L->tmp2);
          x64_movdqu_ldst(s,x64_xmm_tmp0,lhs,0,0);
          x64_movdqu_ldst(s,x64_xmm_tmp1,rhs,0,0);
          x64_pd_op(s,opcode[v->aux],x64_xmm_tmp0,x64_xmm_tmp1);
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_V128_FMA_ACCUM_MEM : {
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned lhs = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned rhs = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          int wide = (v->imm&32u) != 0;
          int strict_ieee = (v->imm&1u) != 0;
          int is_f32 = v->aux == 4;
          if (strict_ieee) {
            /* Strict IEEE-754 dst += lhs * rhs (two roundings, zero scratch-temp
           * store-to-load forwarding stalls; works on SSE2 and 256-bit AVX2). */
            if (wide) {
              x64_ymm_load(s,x64_xmm_tmp0,lhs,0);
              x64_ymm_load(s,x64_xmm_tmp1,rhs,0);
              x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,is_f32?0:1,1);
              x64_put(s,0x59,1); /* vmulps/vmulpd */
              x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
              x64_ymm_load(s,x64_xmm_tmp1,dst,0);
              x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp1,x64_xmm_tmp0,is_f32?0:1,1);
              x64_put(s,0x58,1); /* vaddps/vaddpd */
              x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp0),1);
              x64_ymm_store(s,x64_xmm_tmp0,dst,0);
            } else {
              x64_movdqu_ldst(s,x64_xmm_tmp0,lhs,0,0);
              x64_movdqu_ldst(s,x64_xmm_tmp1,rhs,0,0);
              if (s->use_vex_sse) {
                x64_vex128_sib_w(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,0,is_f32?0:1,1,0);
                x64_put(s,0x59,1); /* vmulps/vmulpd */
                x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
                x64_movdqu_ldst(s,x64_xmm_tmp1,dst,0,0);
                x64_vex128_sib_w(s,x64_xmm_tmp0,x64_xmm_tmp1,x64_xmm_tmp0,0,is_f32?0:1,1,0);
                x64_put(s,0x58,1); /* vaddps/vaddpd */
                x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp0),1);
              } else {
                if (!is_f32) x64_put(s,0x66,1);
                x64_put_rex_opt(s,0,x64_xmm_tmp0,0,x64_xmm_tmp1);
                x64_put(s,0x590f,2); /* mulps/mulpd */
                x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
                x64_movdqu_ldst(s,x64_xmm_tmp1,dst,0,0);
                if (!is_f32) x64_put(s,0x66,1);
                x64_put_rex_opt(s,0,x64_xmm_tmp0,0,x64_xmm_tmp1);
                x64_put(s,0x580f,2); /* addps/addpd */
                x64_put(s,x64_modrm(x64_xmm_tmp0,x64_xmm_tmp1),1);
              }
              x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
            }
          } else if (wide) {
            x64_ymm_load(s,x64_xmm_tmp0,dst,0);
            x64_ymm_load(s,x64_xmm_tmp1,lhs,0);
            x64_fmadd231_mem256(s,x64_xmm_tmp0,x64_xmm_tmp1,rhs,is_f32);
            x64_ymm_store(s,x64_xmm_tmp0,dst,0);
          } else {
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,0);
            x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
            x64_fmadd231_mem128(s,x64_xmm_tmp0,x64_xmm_tmp1,rhs,is_f32);
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          }
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_V128_LANE_MEM : {
          unsigned lane = (unsigned)v->aux&~(unsigned)AIR_LANE_ACCUMULATE;
          if (lane==AIR_LANE_PAIR_ADD64||lane==AIR_LANE_PAIR_MUL32) {
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned rhs = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
            unsigned x = x64_xmm_tmp0, y = x64_xmm_tmp1;
            x64_movdqu_ldst(s,x,src,0,0);
            x64_movdqu_ldst(s,y,rhs,0,0);
            if (lane==AIR_LANE_PAIR_MUL32) {
              x64_pd_op(s,0xef,y,x); /* key = X XOR Y */
              /* PMULUDQ reads only dwords 0 and 2: select key dwords 1 and 3. */
              if (pair_keep_x == -2) {
                pair_keep_x = x64_pair_keep_x_reg(f,L);
                if (pair_keep_x >= 0 && getenv("AIR_CV_TRACE"))
                fprintf(stderr,"AIR_X64_PAIR_KEEP_X xmm=%d\n",pair_keep_x);
              }
              unsigned hi = pair_keep_x >= 0 ? (unsigned)pair_keep_x : x;
              x64_pd_op_imm(s,0x70,hi,y,0xf5);
              x64_pd_op(s,0xf4,y,hi); /* PMULUDQ low/high dwords, full qword product */
              if (hi == x)
              x64_movdqu_ldst(s,x,src,0,0); /* no store yet; preserve overlap semantics */
            }
            x64_pd_op_imm(s,0x70,x,x,0x4e); /* swap adjacent qwords */
            x64_pd_op(s,0xd4,y,x);
            x64_movdqu_ldst(s,x,dst,0,0);
            x64_pd_op(s,0xd4,x,y);
            x64_movdqu_ldst(s,x,dst,0,1);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (lane==AIR_LANE_SPLAT) {
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            if (v->imm==4) {
              x64_movdq_small_ldst(s,x64_xmm_tmp0,src,0,4,0);
              x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x00);
            } else if (v->imm==8) {
              x64_movdq_small_ldst(s,x64_xmm_tmp0,src,0,8,0);
              x64_pd_op(s,0x6c,x64_xmm_tmp0,x64_xmm_tmp0);
            } else if (v->imm==2||v->imm==1) {
              x64_load_mem(s,L->tmp2,src,0,(int)v->imm,0);
              x64_movq_i2f(s,x64_xmm_tmp0,L->tmp2,0);
              if (v->imm==1) x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp0);
              x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
              x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x00);
            } else {
              s->failed = 1;
              break;
            }
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (lane==AIR_LANE_WIDEN_Z||lane==AIR_LANE_WIDEN_S||lane==AIR_LANE_NARROW) {
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned sw = (unsigned)(v->imm&15u),
                dw = (unsigned)((v->imm >> 4)&15u);
            if (lane==AIR_LANE_NARROW) {
              unsigned sb = (16u / sw)*dw;
              x64_movdqu_ldst(s,x64_xmm_tmp0,src,0,0);
              if (sw==2&&dw==1) {
                x64_pshift_imm(s,0x71,6,x64_xmm_tmp0,8);
                x64_pshift_imm(s,0x71,2,x64_xmm_tmp0,8);
                x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0); /* packuswb */
              } else if (sw==4&&dw==2) {
                x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0); /* packssdw */
              } else if (sw==4&&dw==1) {
                x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,24);
                x64_pshift_imm(s,0x72,2,x64_xmm_tmp0,24);
                x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
                x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0);
              } else if (sw==8&&dw==4) {
                x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08); /* pshufd */
              } else if (sw==8&&dw==2) {
                x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08);
                x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
                x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
              } else {
                s->failed = 1;
                break;
              }
              x64_movdq_small_ldst(s,x64_xmm_tmp0,dst,0,sb,1);
            } else {
              unsigned sb = (16u / dw)*sw;
              x64_movdq_small_ldst(s,x64_xmm_tmp0,src,0,sb,0);
              if (lane==AIR_LANE_WIDEN_Z) {
                x64_pd_op(s,0xef,x64_xmm_tmp1,x64_xmm_tmp1);
                if (sw==1) x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp1);
                if (sw<=2&&dw>=4) x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp1);
                if (dw==8) x64_pd_op(s,0x62,x64_xmm_tmp0,x64_xmm_tmp1);
              } else {
                if (sw==1&&dw==2) {
                  x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp0);
                  x64_pshift_imm(s,0x71,4,x64_xmm_tmp0,8);
                } else if (sw==1&&dw==4) {
                  x64_pd_op(s,0x60,x64_xmm_tmp0,x64_xmm_tmp0);
                  x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,24);
                } else if (sw==2&&dw==4) {
                  x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                } else if (sw==2&&dw==8) {
                  x64_pd_op(s,0x61,x64_xmm_tmp0,x64_xmm_tmp0);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                  x64_pd_op(s,0x6f,x64_xmm_tmp1,x64_xmm_tmp0);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp1,31);
                  x64_pd_op(s,0x62,x64_xmm_tmp0,x64_xmm_tmp1);
                } else if (sw==4&&dw==8) {
                  x64_pd_op(s,0x6f,x64_xmm_tmp1,x64_xmm_tmp0);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp1,31);
                  x64_pd_op(s,0x62,x64_xmm_tmp0,x64_xmm_tmp1);
                } else {
                  s->failed = 1;
                  break;
                }
              }
              x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
            }
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (lane==AIR_LANE_MADDW_LO||lane==AIR_LANE_MADDW_HI) {
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            unsigned lhs = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned rhs = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
            x64_movdqu_ldst(s,x64_xmm_tmp0,rhs,0,0);
            x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
            x64_pd_op(s,0xf5,x64_xmm_tmp1,x64_xmm_tmp0); /* pmaddwd */
            x64_pd_op(s,0x6f,x64_xmm_tmp0,x64_xmm_tmp1); /* movdqa */
            x64_psrad_imm(s,x64_xmm_tmp0,31); /* psrad */
            x64_pd_op(s,lane==AIR_LANE_MADDW_LO?0x62:0x6a,
                    x64_xmm_tmp1,x64_xmm_tmp0); /* sign-extend */
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,0);
            x64_pd_op(s,0xd4,x64_xmm_tmp0,x64_xmm_tmp1); /* paddq */
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (lane==AIR_LANE_ADDW32_LO||lane==AIR_LANE_ADDW32_HI) {
            unsigned zero = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,0);
            x64_movdqu_ldst(s,x64_xmm_tmp1,src,0,0);
            x64_pd_op_mem(s,lane==AIR_LANE_ADDW32_LO?0x62:0x6a,x64_xmm_tmp1,zero,0);
            x64_pd_op(s,0xd4,x64_xmm_tmp0,x64_xmm_tmp1);
            x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          int accumulate = ((unsigned)v->aux&AIR_LANE_ACCUMULATE) != 0;
          if (lane==AIR_LANE_MUL && v->imm==4 && !(f->target_features&AIR_FEATURE_SSE4_1)) {
            /* SSE2 PMULUDQ produces qword products from even dwords. Compute
           * even/odd lanes separately, pack low dwords through a reserved
           * GPR (dst's address is materialized last), then interleave.
           * No memory-form alignment assumption and no writes to the
           * destination until all input reads are complete, even on alias. */
            unsigned lhs = x64_read_gpr(s,f,a,L,accumulate?v->a:v->b,L->tmp1);
            unsigned rhs = x64_read_gpr(s,f,a,L,accumulate?v->b:v->c,L->tmp2);
            unsigned x = x64_xmm_tmp0, y = x64_xmm_tmp1;
            x64_movdqu_ldst(s,x,lhs,0,0);
            x64_movdqu_ldst(s,y,rhs,0,0);
            x64_pd_op(s,0xf4,x,y); /* p0/p2 qword products */
            x64_pd_op_imm(s,0x70,x,x,0x88); /* low dwords p0,p2 */
            x64_movq_f2i(s,L->tmp0,x,0);
            x64_movdqu_ldst(s,x,lhs,0,0);
            x64_movdqu_ldst(s,y,rhs,0,0);
            x64_pd_op_imm(s,0x70,x,x,0xf5); /* input lanes 1,1,3,3 */
            x64_pd_op_imm(s,0x70,y,y,0xf5);
            x64_pd_op(s,0xf4,x,y); /* p1/p3 qword products */
            x64_pd_op_imm(s,0x70,x,x,0x88);
            x64_movq_i2f(s,y,L->tmp0,0);
            x64_pd_op(s,0x62,y,x); /* p0,p1,p2,p3 (punpckldq) */
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            x64_movdqu_ldst(s,y,dst,0,1);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned lhs = x64_read_gpr(s,f,a,L,accumulate?v->a:v->b,L->tmp1);
          unsigned rhs = x64_read_gpr(s,f,a,L,accumulate?v->b:v->c,L->tmp2);
          x64_movdqu_ldst(s,x64_xmm_tmp0,lhs,0,0);
          x64_movdqu_ldst(s,x64_xmm_tmp1,rhs,0,0);
          switch (lane) {
            case AIR_LANE_AND : x64_pd_op(s,0xdb,x64_xmm_tmp0,x64_xmm_tmp1);
            break;
            case AIR_LANE_ANDN : x64_pd_op(s,0xdf,x64_xmm_tmp0,x64_xmm_tmp1);
            break;
            case AIR_LANE_OR : x64_pd_op(s,0xeb,x64_xmm_tmp0,x64_xmm_tmp1);
            break;
            case AIR_LANE_XOR : x64_pd_op(s,0xef,x64_xmm_tmp0,x64_xmm_tmp1);
            break;
            case AIR_LANE_ADD : {
              static const uint8_t code[4] = {0xfc, 0xfd, 0xfe, 0xd4};
              unsigned w = (unsigned)__builtin_ctz((unsigned)v->imm);
              x64_pd_op(s,code[w],x64_xmm_tmp0,x64_xmm_tmp1);
              break;
            }
            case AIR_LANE_SUB : {
              static const uint8_t code[4] = {0xf8, 0xf9, 0xfa, 0xfb};
              unsigned w = (unsigned)__builtin_ctz((unsigned)v->imm);
              x64_pd_op(s,code[w],x64_xmm_tmp0,x64_xmm_tmp1);
              break;
            }
            case AIR_LANE_SUBUS :
            if (v->imm==1) x64_pd_op(s,0xd8,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==2) x64_pd_op(s,0xd9,x64_xmm_tmp0,x64_xmm_tmp1);
            else s->failed = 1;
            break;
            case AIR_LANE_FADD : case AIR_LANE_FSUB :
            case AIR_LANE_FMUL : case AIR_LANE_FDIV : {
              static const uint8_t fcode[4] = {0x58, 0x5c, 0x59, 0x5e};
              unsigned op = fcode[lane-AIR_LANE_FADD];
              if (v->imm==4) x64_ps_op(s,op,x64_xmm_tmp0,x64_xmm_tmp1);
              else if (v->imm==8) x64_pd_op(s,op,x64_xmm_tmp0,x64_xmm_tmp1);
              else s->failed = 1;
              break;
            }
            case AIR_LANE_CMPEQ :
            if (v->imm<=4) x64_pd_op(s,0x74u+(unsigned)__builtin_ctz((unsigned)v->imm),x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==8) {
              x64_pd_op(s,0x76,x64_xmm_tmp0,x64_xmm_tmp1);
              x64_pd_op_imm(s,0x70,x64_xmm_tmp1,x64_xmm_tmp0,0xb1);
              x64_pd_op(s,0xdb,x64_xmm_tmp0,x64_xmm_tmp1);
            } else s->failed = 1;
            break;
            case AIR_LANE_CMPSGT :
            if (v->imm<=4) x64_pd_op(s,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm),x64_xmm_tmp0,x64_xmm_tmp1);
            else s->failed = 1;
            break;
            case AIR_LANE_CMPSGE :
            if (v->imm<=4) {
              x64_pd_op(s,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm),x64_xmm_tmp1,x64_xmm_tmp0);
              x64_pd_op(s,0x76,x64_xmm_tmp0,x64_xmm_tmp0);
              x64_pd_op(s,0xef,x64_xmm_tmp0,x64_xmm_tmp1);
            } else s->failed = 1;
            break;
            case AIR_LANE_MUL :
            if (v->imm==2) x64_pd_op(s,0xd5,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4 && (f->target_features&AIR_FEATURE_SSE4_1))
            x64_pd_op38(s,0x40,x64_xmm_tmp0,x64_xmm_tmp1);
            else s->failed = 1;
            break;
            case AIR_LANE_SHL : {
              static const uint8_t code[4] = {0, 0xf1, 0xf2, 0xf3};
              if (v->imm==1) s->failed = 1;
              else x64_pd_op(s,code[__builtin_ctz((unsigned)v->imm)],x64_xmm_tmp0,x64_xmm_tmp1);
              break;
            }
            case AIR_LANE_SHR : {
              static const uint8_t code[4] = {0, 0xd1, 0xd2, 0xd3};
              if (v->imm==1) s->failed = 1;
              else x64_pd_op(s,code[__builtin_ctz((unsigned)v->imm)],x64_xmm_tmp0,x64_xmm_tmp1);
              break;
            }
            case AIR_LANE_SAR : {
              static const uint8_t code[4] = {0, 0xe1, 0xe2, 0};
              if (v->imm==1||v->imm==8) s->failed = 1;
              else x64_pd_op(s,code[__builtin_ctz((unsigned)v->imm)],x64_xmm_tmp0,x64_xmm_tmp1);
              break;
            }
            case AIR_LANE_MIN_U :
            if (v->imm==1)x64_pd_op(s,0xda,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x3b,x64_xmm_tmp0,x64_xmm_tmp1);
            else s->failed = 1;
            break;
            case AIR_LANE_MAX_U :
            if (v->imm==1)x64_pd_op(s,0xde,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x3f,x64_xmm_tmp0,x64_xmm_tmp1);
            else s->failed = 1;
            break;
            case AIR_LANE_MIN_S :
            if (v->imm==2) x64_pd_op(s,0xea,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x39,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4) {
              /* min = (a>b) ? b : a, with only two XMM scratch registers. */
              x64_pd_op(s,0x66,x64_xmm_tmp0,x64_xmm_tmp1); /* mask=a>b */
              x64_pd_op_mem(s,0xdb,x64_xmm_tmp0,rhs,0); /* mask&b */
              x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
              x64_pd_op_mem(s,0x66,x64_xmm_tmp1,rhs,0); /* mask=a>b */
              x64_pd_op_mem(s,0xdf,x64_xmm_tmp1,lhs,0); /* ~mask&a */
              x64_pd_op(s,0xeb,x64_xmm_tmp0,x64_xmm_tmp1);
            } else s->failed = 1;
            break;
            case AIR_LANE_MAX_S :
            if (v->imm==2) x64_pd_op(s,0xee,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4&&!accumulate&&(f->target_features&AIR_FEATURE_SSE4_1))x64_pd_op38(s,0x3d,x64_xmm_tmp0,x64_xmm_tmp1);
            else if (v->imm==4) {
              x64_pd_op(s,0x66,x64_xmm_tmp0,x64_xmm_tmp1);
              x64_pd_op_mem(s,0xdf,x64_xmm_tmp0,rhs,0); /* ~mask&b */
              x64_movdqu_ldst(s,x64_xmm_tmp1,lhs,0,0);
              x64_pd_op_mem(s,0x66,x64_xmm_tmp1,rhs,0);
              x64_pd_op_mem(s,0xdb,x64_xmm_tmp1,lhs,0);
              x64_pd_op(s,0xeb,x64_xmm_tmp0,x64_xmm_tmp1);
            } else s->failed = 1;
            break;
            default : s->failed = 1;
            break;
          }
          if (s->failed) break;
          x64_movdqu_ldst(s,x64_xmm_tmp0,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_V256_LANE_MEM : {
          unsigned lane = (unsigned)v->aux&~(unsigned)AIR_LANE_ACCUMULATE;
          if (lane==AIR_LANE_SPLAT) {
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned op = v->imm == 1 ? 0x78u : v->imm == 2
                ? 0x79u : v->imm == 4 ? 0x58u : v->imm == 8 ? 0x59u : 0u;
            if (!op) {
              s->failed = 1;
              break;
            }
            x64_vex256_map(s,x64_xmm_tmp0,0,src,1,2);
            x64_put(s,(uint8_t)op,1);
            x64_mem_disp(s,x64_xmm_tmp0,src,0);
            x64_ymm_store(s,x64_xmm_tmp0,dst,0);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (lane==AIR_LANE_WIDEN_Z||lane==AIR_LANE_WIDEN_S||lane==AIR_LANE_NARROW) {
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned sw = (unsigned)(v->imm&15u),
                dw = (unsigned)((v->imm >> 4)&15u);
            if (lane==AIR_LANE_NARROW) {
              unsigned sb = (16u / sw)*dw;
              for (unsigned half=0;half<2;++half) {
                int32_t sd = (int32_t)(half*16u), dd = (int32_t)(half*sb);
                x64_movdqu_ldst(s,x64_xmm_tmp0,src,sd,0);
                if (sw==2&&dw==1) {
                  x64_pshift_imm(s,0x71,6,x64_xmm_tmp0,8);
                  x64_pshift_imm(s,0x71,2,x64_xmm_tmp0,8);
                  x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0);
                } else if (sw==4&&dw==2) {
                  x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                  x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
                } else if (sw==4&&dw==1) {
                  x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,24);
                  x64_pshift_imm(s,0x72,2,x64_xmm_tmp0,24);
                  x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
                  x64_pd_op(s,0x67,x64_xmm_tmp0,x64_xmm_tmp0);
                } else if (sw==8&&dw==4) {
                  x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08);
                } else if (sw==8&&dw==2) {
                  x64_pd_op_imm(s,0x70,x64_xmm_tmp0,x64_xmm_tmp0,0x08);
                  x64_pshift_imm(s,0x72,6,x64_xmm_tmp0,16);
                  x64_pshift_imm(s,0x72,4,x64_xmm_tmp0,16);
                  x64_pd_op(s,0x6b,x64_xmm_tmp0,x64_xmm_tmp0);
                } else {
                  s->failed = 1;
                  break;
                }
                x64_movdq_small_ldst(s,x64_xmm_tmp0,dst,dd,sb,1);
              }
            } else {
              unsigned base_op = lane == AIR_LANE_WIDEN_Z ? 0x30u : 0x20u;
              unsigned off = sw == 1 ? (dw == 2 ? 0u : dw == 4
                  ? 1u : 2u) : sw == 2 ? (dw == 4 ? 3u : 4u) : 5u;
              x64_vex256_map(s,x64_xmm_tmp0,0,src,1,2);
              x64_put(s,(uint8_t)(base_op+off),1);
              x64_mem_disp(s,x64_xmm_tmp0,src,0);
              x64_ymm_store(s,x64_xmm_tmp0,dst,0);
            }
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (lane==AIR_LANE_MADDW_LO||lane==AIR_LANE_MADDW_HI) {
            s->failed = 1;
            break;
          }
          if (lane==AIR_LANE_ADDW32_LO||lane==AIR_LANE_ADDW32_HI) {
            unsigned zero = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
            unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
            unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            x64_ymm_load(s,x64_xmm_tmp0,dst,0);
            x64_ymm_load(s,x64_xmm_tmp1,src,0);
            x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,zero,1,
                         lane==AIR_LANE_ADDW32_LO?0x62:0x6a);
            x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd4);
            x64_ymm_store(s,x64_xmm_tmp0,dst,0);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          int accumulate = ((unsigned)v->aux&AIR_LANE_ACCUMULATE) != 0;
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned lhs = x64_read_gpr(s,f,a,L,accumulate?v->a:v->b,L->tmp1);
          unsigned rhs = x64_read_gpr(s,f,a,L,accumulate?v->b:v->c,L->tmp2);
          x64_ymm_load(s,x64_xmm_tmp0,lhs,0);
          x64_ymm_load(s,x64_xmm_tmp1,rhs,0);
          switch (lane) {
            case AIR_LANE_AND : x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xdb);
            break;
            case AIR_LANE_ANDN : x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xdf);
            break;
            case AIR_LANE_OR : x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xeb);
            break;
            case AIR_LANE_XOR : x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xef);
            break;
            case AIR_LANE_ADD : {
              static const uint8_t code[4] = {0xfc, 0xfd, 0xfe, 0xd4};
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
              break;
            }
            case AIR_LANE_SUB : {
              static const uint8_t code[4] = {0xf8, 0xf9, 0xfa, 0xfb};
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
              break;
            }
            case AIR_LANE_SUBUS :
            if (v->imm==1) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd8);
            else if (v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd9);
            else s->failed = 1;
            break;
            case AIR_LANE_FADD : case AIR_LANE_FSUB :
            case AIR_LANE_FMUL : case AIR_LANE_FDIV : {
              static const uint8_t fcode[4] = {0x58, 0x5c, 0x59, 0x5e};
              unsigned op = fcode[lane-AIR_LANE_FADD];
              if (v->imm==4) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,0,op);
              else if (v->imm==8) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,op);
              else s->failed = 1;
              break;
            }
            case AIR_LANE_CMPEQ :
            if (v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x74u+(unsigned)__builtin_ctz((unsigned)v->imm));
            else if (v->imm==8) {
              x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,2);
              x64_put(s,0x29,1);
              x64_put(s,(uint8_t)(0xc0u|((x64_xmm_tmp0&7u)<<3)|(x64_xmm_tmp1&7u)),1);
            } else s->failed = 1;
            break;
            case AIR_LANE_CMPSGT :
            if (v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm));
            else s->failed = 1;
            break;
            case AIR_LANE_CMPSGE :
            if (v->imm<=4) {
              x64_ymm_op(s,x64_xmm_tmp1,x64_xmm_tmp1,x64_xmm_tmp0,1,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm));
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp0,1,0x76);
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp1,x64_xmm_tmp0,1,0xef);
            } else s->failed = 1;
            break;
            case AIR_LANE_MUL :
            if (v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xd5);
            else if (v->imm==4 && (f->target_features&AIR_FEATURE_SSE4_1)) {
              x64_vex256_map(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,2);
              x64_put(s,0x40,1);
              x64_put(s,(uint8_t)(0xc0u|((x64_xmm_tmp0&7u)<<3)|(x64_xmm_tmp1&7u)),1);
            } else s->failed = 1;
            break;
            case AIR_LANE_SHL : {
              static const uint8_t code[4] = {0, 0xf1, 0xf2, 0xf3};
              if (v->imm==1) s->failed = 1;
              else x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
              break;
            }
            case AIR_LANE_SHR : {
              static const uint8_t code[4] = {0, 0xd1, 0xd2, 0xd3};
              if (v->imm==1) s->failed = 1;
              else x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
              break;
            }
            case AIR_LANE_SAR : {
              static const uint8_t code[4] = {0, 0xe1, 0xe2, 0};
              if (v->imm==1||v->imm==8) s->failed = 1;
              else x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,code[__builtin_ctz((unsigned)v->imm)]);
              break;
            }
            case AIR_LANE_MIN_U :
            if (v->imm==1)x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xda);
            else if (v->imm==4)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x3b);
            else s->failed = 1;
            break;
            case AIR_LANE_MAX_U :
            if (v->imm==1)x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xde);
            else if (v->imm==4)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x3f);
            else s->failed = 1;
            break;
            case AIR_LANE_MIN_S :
            if (v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xea);
            else if (v->imm==4&&!accumulate)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x39);
            else if (v->imm==4) {
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x66);
              x64_ymm_op_mem(s,x64_xmm_tmp0,x64_xmm_tmp0,rhs,1,0xdb);
              x64_ymm_load(s,x64_xmm_tmp1,lhs,0);
              x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,rhs,1,0x66);
              x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,lhs,1,0xdf);
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xeb);
            } else s->failed = 1;
            break;
            case AIR_LANE_MAX_S :
            if (v->imm==2) x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xee);
            else if (v->imm==4&&!accumulate)x64_ymm_op38(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x3d);
            else if (v->imm==4) {
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0x66);
              x64_ymm_op_mem(s,x64_xmm_tmp0,x64_xmm_tmp0,rhs,1,0xdf);
              x64_ymm_load(s,x64_xmm_tmp1,lhs,0);
              x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,rhs,1,0x66);
              x64_ymm_op_mem(s,x64_xmm_tmp1,x64_xmm_tmp1,lhs,1,0xdb);
              x64_ymm_op(s,x64_xmm_tmp0,x64_xmm_tmp0,x64_xmm_tmp1,1,0xeb);
            } else s->failed = 1;
            break;
            default : s->failed = 1;
            break;
          }
          if (s->failed) break;
          x64_ymm_store(s,x64_xmm_tmp0,dst,0);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_V256_CMP : {
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned lhs = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned rhs = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          unsigned x = x64_xmm_tmp0, y = x64_xmm_tmp1;
          x64_ymm_load(s,x,lhs,0);
          x64_ymm_load(s,y,rhs,0);
          if (v->aux<3) {
            x64_ymm_op(s,x,x,y,1,0x74u+(unsigned)v->aux); /* vpcmpeq{b,w,d} */
          } else if (v->aux<6) {
            x64_ymm_op(s,y,y,x,1,0x64u+(unsigned)(v->aux-3)); /* b > a */
            x64_ymm_op(s,x,x,x,1,0x76); /* all ones */
            x64_ymm_op(s,x,y,x,1,0xef); /* !(b > a) */
          } else if (v->aux<9) {
            x64_ymm_op(s,x,x,y,1,0x64u+(unsigned)(v->aux-6)); /* vpcmpgt{b,w,d} */
          } else if (v->aux==9) {
            x64_vex256_map(s,x,x,y,1,2);
            x64_put(s,0x29,1); /* vpcmpeqq */
            x64_put(s,(uint8_t)(0xc0u|((x&7u)<<3)|(y&7u)),1);
          } else {
            s->failed = 1;
            break;
          }
          x64_ymm_store(s,x,dst,0);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_V256_MOVEMASK : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s,f,a,L,v->a,L->tmp1);
          x64_ymm_load(s,x64_xmm_tmp0,src,0);
          x64_vex256(s,dst,0,x64_xmm_tmp0,1);
          x64_put(s,0xd7,1);
          x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_SVEC_REDUCE : {
          if (!x64_can_reduce(f, v)) {
            s->failed = 1;
            break;
          }
          unsigned src = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          x64_reduce(s, f->v[v->a].vec_bytes, src, dst, (AirType)v->imm, v->aux == AIR_LANE_XOR);
          x64_store_result_gpr(s, a, L, i, dst);
          break;
        }
        case AIR_V128_LOAD : {
          if (v->aux != AIR_VEC_MEM_ALIGNED && L->holes && L->holes->simd &&
            x64_vec_mem_rhs_mode(f, a, L, b, i)) {
            vec_mem_at = i + 1;
            vec_base = (unsigned)x64_optional_reg(L, a, v->a, i);
            break;
          }
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned vb = air_val_vec_bytes(v);
          const X64AddrPlan *ap = v->aux == AIR_VEC_MEM_ALIGNED
              ? NULL : x64_addr_plan_at(L, i, 0);
          if (ap && !ap->is_lea) {
            int32_t disp = ap->disp;
            unsigned base;
            if (ap->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
              if (fd < INT32_MIN || fd > INT32_MAX) return 0;
              base = 5 /* rbp */;
              disp = (int32_t)fd;
            } else {
              base = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
            }
            int idx = ap->index == X64_ADDR_NONE ? -1
            : (ap->index == ap->base ? (int)base
                : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2));
            x64_vec_load_scaled_disp(s, vb, dst, base, idx, ap->scale, disp);
            x64_store_result_vec(s, a, L, i, vb, dst);
            break;
          }
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          if (v->aux == AIR_VEC_MEM_ALIGNED) {
            if (vb == 32u) x64_ymm_load_aligned(s, dst, addr, 0);
            else if (vb == 16u) x64_movaps_ldst(s, dst, addr, 0, 0);
            else x64_vec_load(s, vb, dst, addr, 0);
          } else if (vb == 32u && v->aux >= 1 && v->aux <= 6) {
            /* AVX2 widening loads: vpmovsx{bd,wd,dq} (0x21,0x23,0x25) and
           * vpmovzx{bd,wd,dq} (0x31,0x33,0x35) directly from memory into YMM. */
            static const uint8_t wop[6] = {0x21, 0x23, 0x25, 0x31, 0x33, 0x35};
            x64_vex256_map_w(s, dst, 0, addr, 1, 2, 0);
            x64_put(s, wop[v->aux - 1], 1);
            x64_mem_disp(s, dst, addr, 0);
          } else if (vb == 16u && v->aux >= 1 && v->aux <= 6) {
            /* SSE2 / VEX.128 widening loads (1..3 signed, 4..6 unsigned). */
            unsigned tmp = x64_xmm_tmp1;
            unsigned nbytes = (v->aux == 1 || v->aux == 4) ? 4u : 8u;
            x64_movdq_small_ldst(s, dst, addr, 0, nbytes, 0);
            if (v->aux >= 4) {
              x64_pd_op(s, 0xef, tmp, tmp); /* pxor tmp, tmp */
              if (v->aux == 4) {
                x64_pd_op(s, 0x60, dst, tmp); /* punpcklbw */
                x64_pd_op(s, 0x61, dst, tmp); /* punpcklwd */
              } else if (v->aux == 5) {
                x64_pd_op(s, 0x61, dst, tmp); /* punpcklwd */
              } else {
                x64_pd_op(s, 0x62, dst, tmp); /* punpckldq */
              }
            } else if (v->aux == 1) {
              x64_pd_op(s, 0x60, dst, dst);
              x64_pd_op(s, 0x61, dst, dst);
              x64_pshift_imm(s, 0x72, 4, dst, 24); /* psrad 24 */
            } else if (v->aux == 2) {
              x64_pd_op(s, 0x61, dst, dst);
              x64_pshift_imm(s, 0x72, 4, dst, 16); /* psrad 16 */
            } else {
              x64_movapd(s, tmp, dst);
              x64_pshift_imm(s, 0x72, 4, tmp, 31); /* psrad 31 */
              x64_pd_op(s, 0x62, dst, tmp); /* punpckldq */
            }
          } else {
            x64_vec_load(s,vb,dst,addr,0);
          }
          x64_store_result_vec(s,a,L,i,vb,dst);
          break;
        }
        case AIR_V128_STORE : {
          unsigned val = x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp0);
          unsigned vb = air_val_vec_bytes(&f->v[v->b]);
          const X64AddrPlan *ap = v->aux == AIR_VEC_MEM_ALIGNED
              ? NULL : x64_addr_plan_at(L, i, 0);
          if (ap && !ap->is_lea) {
            int32_t disp = ap->disp;
            unsigned base;
            if (ap->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
              if (fd < INT32_MIN || fd > INT32_MAX) return 0;
              base = 5 /* rbp */;
              disp = (int32_t)fd;
            } else {
              base = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
            }
            int idx = ap->index == X64_ADDR_NONE ? -1
            : (ap->index == ap->base ? (int)base
                : (int)x64_read_gpr(s, f, a, L, ap->index, L->tmp2));
            x64_vec_store_scaled_disp(s, vb, val, base, idx, ap->scale, disp);
            break;
          }
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          if (v->aux == AIR_VEC_MEM_ALIGNED) {
            if (vb == 32u) x64_ymm_store_aligned(s, val, addr, 0);
            else if (vb == 16u) x64_movaps_ldst(s, val, addr, 0, 1);
            else x64_vec_store(s, vb, val, addr, 0);
          } else {
            x64_vec_store(s,vb,val,addr,0);
          }
          break;
        }
        case AIR_V128_BIN_RR : {
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned x = x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp0);
          unsigned y = x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
          static const uint8_t code[] = {0xdb, 0xeb, 0xef};
          x64_pd_op(s,code[v->aux],x,y);
          x64_movdqu_ldst(s,x,addr,0,1);
          x64_store_result_gpr(s,a,L,i,addr);
          break;
        }
        case AIR_V128_LANE_RR : {
          unsigned vb = air_val_vec_bytes(v);
          if (v->aux == AIR_LANE_PAIR_ADD64 || v->aux == AIR_LANE_PAIR_MUL32) {
            /* A pure term, not a destructive memory accumulator. The two fixed
           * temps never alias assigned inputs; delay the result write until both
           * inputs have been consumed, including when a colored home is shared. */
            unsigned t = x64_xmm_tmp0, k = x64_xmm_tmp1;
            unsigned x = x64_read_xmm(s, f, a, L, v->a, t);
            unsigned y = x64_read_xmm(s, f, a, L, v->b, k);
            x64_movapd(s, k, y);
            if (v->aux == AIR_LANE_PAIR_MUL32) {
              x64_pd_op(s, 0xef, k, x);
              x64_pd_op_imm(s, 0x70, t, k, 0xf5);
              x64_pd_op(s, 0xf4, k, t);
              /* Only a private SSA spill can need reloading, never user memory. */
              x = x64_read_xmm(s, f, a, L, v->a, t);
            }
            x64_pd_op_imm(s, 0x70, t, x, 0x4e);
            x64_pd_op(s, 0xd4, k, t);
            x64_store_result_vec(s, a, L, i, vb, k);
            break;
          }
          if (i == vec_mem_at) {
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            unsigned lhs = (unsigned)x64_optional_reg(L, a, v->a, i);
            unsigned pp = 1u, wbit = (v->imm == 8) ? 1u : 0u, op = 0;
            switch ((unsigned)v->aux) {
              case AIR_LANE_ADD : op = (v->imm == 8) ? 0xd4u : 0xfeu;
              break;
              case AIR_LANE_XOR : op = 0xefu;
              wbit = 1u;
              break;
              case AIR_LANE_FADD : op = 0x58u;
              pp = (v->imm == 4) ? 0u : 1u;
              break;
              case AIR_LANE_FSUB : op = 0x5cu;
              pp = (v->imm == 4) ? 0u : 1u;
              break;
              case AIR_LANE_FMUL : op = 0x59u;
              pp = (v->imm == 4) ? 0u : 1u;
              break;
              case AIR_LANE_FMIN : op = 0x5du;
              pp = (v->imm == 4) ? 0u : 1u;
              break;
              case AIR_LANE_FMAX : op = 0x5fu;
              pp = (v->imm == 4) ? 0u : 1u;
              break;
              default : s->failed = 1;
              break;
            }
            if (vb == 32) {
              x64_ymm_op_mem(s, dst, lhs, vec_base, pp, op);
            } else {
              x64_evex512(s, dst, lhs, vec_base, pp, 1, wbit);
              x64_put(s, op, 1);
              x64_evex_mem_disp(s, dst, vec_base, 0);
            }
            x64_store_result_vec(s, a, L, i, vb, dst);
            break;
          }
          if (vb == 64u) {
            /* Pure AVX-512F EVEX.512 register-SSA lane op (zmm0..zmm15).
           * Uses vpandq/vporq/vpxorq/vpandnq (AVX-512F) rather than vandpd (AVX-512DQ). */
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            unsigned lhs = x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
            unsigned rhs = (v->aux == AIR_LANE_FSQRT
                            || v->aux == AIR_LANE_I32_TO_F32)
                ? lhs : x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
            unsigned w = (v->imm == 8) ? 1u : 0u;
            unsigned fpp = (v->imm == 4) ? 0u : 1u;
            switch ((unsigned)v->aux) {
              case AIR_LANE_FADD : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x58);
              break;
              case AIR_LANE_FSUB : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5c);
              break;
              case AIR_LANE_FMUL : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x59);
              break;
              case AIR_LANE_FDIV : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5e);
              break;
              case AIR_LANE_FMIN : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5d);
              break;
              case AIR_LANE_FMAX : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x5f);
              break;
              case AIR_LANE_FSQRT : x64_zmm_op(s,dst,0,lhs,fpp,1,w,0x51);
              break;
              case AIR_LANE_I32_TO_F32 : x64_zmm_op(s,dst,0,lhs,0,1,0,0x5b);
              break;
              case AIR_LANE_ADD : x64_zmm_op(s,dst,lhs,rhs,1,1,w,w?0xd4u:0xfeu);
              break;
              case AIR_LANE_SUB : x64_zmm_op(s,dst,lhs,rhs,1,1,w,w?0xfbu:0xfau);
              break;
              case AIR_LANE_MUL : x64_zmm_op(s,dst,lhs,rhs,1,2,0,0x40);
              break; /* vpmulld */
              case AIR_LANE_AND : x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xdb);
              break; /* vpandq */
              case AIR_LANE_ANDN : x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xdf);
              break; /* vpandnq */
              case AIR_LANE_OR : x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xeb);
              break; /* vporq */
              case AIR_LANE_XOR : x64_zmm_op(s,dst,lhs,rhs,1,1,1,0xef);
              break; /* vpxorq */
              case AIR_LANE_UNPACKLO : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x14);
              break;
              case AIR_LANE_UNPACKHI : x64_zmm_op(s,dst,lhs,rhs,fpp,1,w,0x15);
              break;
              default : s->failed = 1;
              break;
            }
            x64_store_result_vec(s,a,L,i,64u,dst);
            break;
          }
          if (vb == 32u) {
            /* 3-address VEX.256 register-SSA lane op: non-destructive dst = lhs OP rhs. */
            unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
            unsigned lhs = x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
            unsigned rhs = (v->aux == AIR_LANE_FSQRT
                            || v->aux == AIR_LANE_SCAN_ADD ||
                            v->aux == AIR_LANE_SPLAT_LAST
                            || v->aux == AIR_LANE_I32_TO_F32 ||
                            v->aux == AIR_LANE_SHL || v->aux == AIR_LANE_SHR ||
                            v->aux == AIR_LANE_ROTL || v->aux == AIR_LANE_PERMUTE_QWORDS)
                ? lhs : x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
            unsigned pp = ((v->imm&0xffu) == 4u) ? 0u : 1u;
            switch ((unsigned)v->aux) {
              case AIR_LANE_FADD : x64_ymm_op(s,dst,lhs,rhs,pp,0x58);
              break;
              case AIR_LANE_FSUB : x64_ymm_op(s,dst,lhs,rhs,pp,0x5c);
              break;
              case AIR_LANE_FMUL : x64_ymm_op(s,dst,lhs,rhs,pp,0x59);
              break;
              case AIR_LANE_FDIV : x64_ymm_op(s,dst,lhs,rhs,pp,0x5e);
              break;
              case AIR_LANE_FMIN : x64_ymm_op(s,dst,lhs,rhs,pp,0x5d);
              break;
              case AIR_LANE_FMAX : x64_ymm_op(s,dst,lhs,rhs,pp,0x5f);
              break;
              case AIR_LANE_FSQRT : x64_ymm_op(s,dst,0,lhs,pp,0x51);
              break;
              case AIR_LANE_I32_TO_F32 : x64_ymm_op(s,dst,0,lhs,0,0x5b);
              break;
              case AIR_LANE_SHL :
              case AIR_LANE_SHR : {
                unsigned eb = (unsigned)(v->imm & 0xffu);
                unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
                unsigned sop = eb == 2u ? 0x71u : (eb == 4u ? 0x72u : 0x73u);
                unsigned grp = (v->aux == AIR_LANE_SHL) ? 6u : 2u;
                x64_ymm_op_imm(s, grp, dst, lhs, 1, sop, cnt);
                break;
              }
              case AIR_LANE_ROTL : {
                unsigned eb = (unsigned)(v->imm & 0xffu);
                unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
                unsigned sop = (eb == 4u) ? 0x72u : 0x73u;
                unsigned t = x64_xmm_tmp1;
                x64_ymm_op_imm(s, 6, t, lhs, 1, sop, cnt);
                x64_ymm_op_imm(s, 2, dst, lhs, 1, sop, eb * 8u - cnt);
                x64_ymm_op(s, dst, dst, t, 1, 0xeb);
                break;
              }
              case AIR_LANE_SCAN_ADD : {
                /* Intra-YMM Hillis-Steele inclusive prefix sum (8xI32 or 4xI64):
             *   vpslldq t, x, 4/8; vpadd{d,q} d, x, t; ...; vperm2i128(0x08); vpadd */
                unsigned t = x64_xmm_tmp1;
                if (v->imm == 4) {
                  x64_ymm_op_imm(s, 7, t, lhs, 1, 0x73, 4); /* vpslldq t, lhs, 4 */
                  x64_ymm_op(s, dst, lhs, t, 1, 0xfe); /* vpaddd dst, lhs, t */
                  x64_ymm_op_imm(s, 7, t, dst, 1, 0x73, 8); /* vpslldq t, dst, 8 */
                  x64_ymm_op(s, dst, dst, t, 1, 0xfe); /* vpaddd dst, dst, t */
                  x64_ymm_op_imm(s, t, 0, dst, 1, 0x70, 0xff); /* vpshufd t, dst, 0xff */
                  x64_vex256_map_w(s, t, t, t, 1, 3, 0);
                  x64_put(s, 0x46, 1);
                  x64_put(s, (uint8_t)(0xc0u | ((t & 7u) << 3) | (t & 7u)), 1);
                  x64_put(s, 0x08, 1); /* vperm2i128 t, t, t, 0x08 */
                  x64_ymm_op(s, dst, dst, t, 1, 0xfe); /* vpaddd dst, dst, t */
                } else {
                  x64_ymm_op_imm(s, 7, t, lhs, 1, 0x73, 8); /* vpslldq t, lhs, 8 */
                  x64_ymm_op(s, dst, lhs, t, 1, 0xd4); /* vpaddq dst, lhs, t */
                  x64_ymm_op_imm(s, t, 0, dst, 1, 0x70, 0xee); /* vpshufd t, dst, 0xee */
                  x64_vex256_map_w(s, t, t, t, 1, 3, 0);
                  x64_put(s, 0x46, 1);
                  x64_put(s, (uint8_t)(0xc0u | ((t & 7u) << 3) | (t & 7u)), 1);
                  x64_put(s, 0x08, 1); /* vperm2i128 t, t, t, 0x08 */
                  x64_ymm_op(s, dst, dst, t, 1, 0xd4); /* vpaddq dst, dst, t */
                }
                break;
              }
              case AIR_LANE_SPLAT_LAST : {
                /* Broadcast top lane (lane 7 for I32 or lane 3 for I64) across full YMM. */
                x64_vex256_map_w(s, dst, lhs, lhs, 1, 3, 0);
                x64_put(s, 0x46, 1);
                x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (lhs & 7u)), 1);
                x64_put(s, 0x11, 1); /* vperm2i128 dst, lhs, lhs, 0x11 */
                x64_ymm_op_imm(s, dst, 0, dst, 1, 0x70, v->imm == 4 ? 0xffu : 0xeeu);
                break;
              }
              case AIR_LANE_ADD : {
                static const uint8_t code[4] = {0xfc, 0xfd, 0xfe, 0xd4};
                x64_ymm_op(s,dst,lhs,rhs,1,code[__builtin_ctz((unsigned)v->imm)]);
                break;
              }
              case AIR_LANE_SUB : {
                static const uint8_t code[4] = {0xf8, 0xf9, 0xfa, 0xfb};
                x64_ymm_op(s,dst,lhs,rhs,1,code[__builtin_ctz((unsigned)v->imm)]);
                break;
              }
              case AIR_LANE_MUL :
              if (v->imm == 2) x64_ymm_op(s,dst,lhs,rhs,1,0xd5);
              else if (v->imm == 4) x64_ymm_op38(s,dst,lhs,rhs,1,0x40); /* vpmulld */
              else {
                /* 4x64-bit lane multiply via vpmuludq: lo*lo + ((hi*lo + lo*hi) << 32). */
                unsigned t0 = x64_xmm_tmp0, t1 = x64_xmm_tmp1;
                int lreg = -1, lspill = -1, rreg = -1, rspill = -1;
                x64_selected_home(s, a, L, v->a, 0, &lreg, &lspill);
                x64_selected_home(s, a, L, v->b, 0, &rreg, &rspill);
                if (lreg >= 0 && rreg >= 0) {
                  x64_ymm_op_imm(s, 2, t0, (unsigned)lreg, 1, 0x73, 32);
                  x64_ymm_op(s, t0, t0, (unsigned)rreg, 1, 0xf4);
                  x64_ymm_op_imm(s, 2, t1, (unsigned)rreg, 1, 0x73, 32);
                  x64_ymm_op(s, t1, t1, (unsigned)lreg, 1, 0xf4);
                  x64_ymm_op(s, t0, t0, t1, 1, 0xd4);
                  x64_ymm_op_imm(s, 6, t0, t0, 1, 0x73, 32);
                  x64_ymm_op(s, t1, (unsigned)lreg, (unsigned)rreg, 1, 0xf4);
                  x64_ymm_op(s, dst, t1, t0, 1, 0xd4);
                } else {
                  unsigned mem_id = (lreg < 0) ? v->a : v->b;
                  unsigned oth_id = (lreg < 0) ? v->b : v->a;
                  int mem_sp = (lreg < 0) ? lspill : rspill;
                  int32_t mdisp = x64_spill_disp(L, mem_sp);
                  unsigned mv = x64_read_xmm(s, f, a, L, mem_id, t0);
                  unsigned ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                  x64_ymm_op_imm(s, 2, t0, mv, 1, 0x73, 32);
                  x64_ymm_op(s, t0, t0, ov, 1, 0xf4);
                  x64_ymm_op_imm(s, 2, t1, ov, 1, 0x73, 32);
                  x64_vex256(s, t1, t1, 5, 1);
                  x64_put(s, 0xf4, 1);
                  x64_mem_disp(s, t1, 5, mdisp);
                  x64_ymm_op(s, t0, t0, t1, 1, 0xd4);
                  x64_ymm_op_imm(s, 6, t0, t0, 1, 0x73, 32);
                  ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                  x64_vex256(s, t1, ov, 5, 1);
                  x64_put(s, 0xf4, 1);
                  x64_mem_disp(s, t1, 5, mdisp);
                  x64_ymm_op(s, dst, t1, t0, 1, 0xd4);
                }
              }
              break;
              case AIR_LANE_SHL_COUNT: case AIR_LANE_SHR_COUNT: {
                unsigned width=(unsigned)v->imm;
                unsigned opcode=(v->aux==AIR_LANE_SHL_COUNT ? 0xf1u : 0xd1u) +
                                (width==2?0:width==4?1:2);
                x64_ymm_op(s,dst,lhs,rhs,1,opcode);
                break;
              }
              case AIR_LANE_PERMUTE_QWORDS:
                x64_vex256_map_w(s,dst,0,lhs,1,3,1);
                x64_put(s,0x00,1);
                x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(lhs&7u)),1);
                x64_put(s,(uint8_t)(v->imm>>8),1);
                break;
              case AIR_LANE_SHUFFLE_BYTES:
                x64_ymm_op38(s,dst,lhs,rhs,1,0x00); /* VPSHUFB */
                break;
              case AIR_LANE_CMPEQ:
              case AIR_LANE_CMPSGT:
                if (v->imm==8) x64_ymm_op38(s,dst,lhs,rhs,1,v->aux==AIR_LANE_CMPEQ?0x29:0x37);
                else x64_ymm_op(s,dst,lhs,rhs,1,(v->aux==AIR_LANE_CMPEQ?0x74u:0x64u)+__builtin_ctz((unsigned)v->imm));
                break;
              case AIR_LANE_AND : x64_ymm_op(s,dst,lhs,rhs,1,0xdb);
              break;
              case AIR_LANE_ANDN : x64_ymm_op(s,dst,lhs,rhs,1,0xdf);
              break;
              case AIR_LANE_OR : x64_ymm_op(s,dst,lhs,rhs,1,0xeb);
              break;
              case AIR_LANE_XOR : x64_ymm_op(s,dst,lhs,rhs,1,0xef);
              break;
              case AIR_LANE_UNPACKLO : x64_ymm_op(s,dst,lhs,rhs,pp,0x14);
              break;
              case AIR_LANE_UNPACKHI : x64_ymm_op(s,dst,lhs,rhs,pp,0x15);
              break;
              case AIR_LANE_SHUFFLE :
              x64_ymm_op_imm(s,dst,lhs,rhs,pp,0xc6,(unsigned)((v->imm>>8)&0xffu));
              break;
              case AIR_LANE_PERMUTE2F128 :
              x64_vex256_map_w(s,dst,lhs,rhs,1,3,0);
              x64_put(s,0x06,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(rhs&7u)),1);
              x64_put(s,(uint8_t)((v->imm>>8)&0xffu),1);
              break;
              case AIR_LANE_FCMP :
              x64_ymm_op_imm(s,dst,lhs,rhs,pp,0xc2,(unsigned)((v->imm>>8)&0xffu));
              break;
              default : s->failed = 1;
              break;
            }
            x64_store_result_vec(s,a,L,i,32u,dst);
            break;
          }
          /* 2-address SSE2/VEX.128 register-SSA lane op: preserve rhs if dst aliases it. */
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          if (v->aux == AIR_LANE_MUL &&
            (v->imm == 8u || (v->imm == 4u && !s->use_vex_sse &&
                              !(f->target_features & AIR_FEATURE_SSE4_1)))) {
            unsigned t0 = x64_xmm_tmp0, t1 = x64_xmm_tmp1;
            int lreg = -1, lspill = -1, rreg = -1, rspill = -1;
            x64_selected_home(s, a, L, v->a, 0, &lreg, &lspill);
            x64_selected_home(s, a, L, v->b, 0, &rreg, &rspill);
            if (v->imm == 4u) {
              /* SSE2 4x32-bit lane multiply via two pmuludq + unpack. */
              if (lreg >= 0 && rreg >= 0) {
                x64_movapd(s, t0, (unsigned)lreg);
                x64_pshift_imm(s, 0x73, 2, t0, 32);
                x64_movapd(s, t1, (unsigned)rreg);
                x64_pshift_imm(s, 0x73, 2, t1, 32);
                x64_pd_op(s, 0xf4, t1, t0);
                x64_pd_op_imm(s, 0x70, t1, t1, 0x08);
                x64_movapd(s, t0, (unsigned)lreg);
                x64_pd_op(s, 0xf4, t0, (unsigned)rreg);
                x64_pd_op_imm(s, 0x70, t0, t0, 0x08);
                x64_pd_op(s, 0x62, t0, t1);
                x64_movapd(s, dst, t0);
              } else {
                unsigned mem_id = (lreg < 0) ? v->a : v->b;
                unsigned oth_id = (lreg < 0) ? v->b : v->a;
                int mem_sp = (lreg < 0) ? lspill : rspill;
                int32_t mdisp = x64_spill_disp(L, mem_sp);
                unsigned mv = x64_read_xmm(s, f, a, L, mem_id, t0);
                unsigned ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                x64_movapd(s, t0, mv);
                x64_pshift_imm(s, 0x73, 2, t0, 32);
                x64_movapd(s, t1, ov);
                x64_pshift_imm(s, 0x73, 2, t1, 32);
                x64_pd_op(s, 0xf4, t1, t0);
                x64_pd_op_imm(s, 0x70, t1, t1, 0x08);
                ov = x64_read_xmm(s, f, a, L, oth_id, t0);
                x64_movapd(s, t0, ov);
                x64_pd_op_mem(s, 0xf4, t0, 5, mdisp);
                x64_pd_op_imm(s, 0x70, t0, t0, 0x08);
                x64_pd_op(s, 0x62, t0, t1);
                x64_movapd(s, dst, t0);
              }
            } else {
              /* SSE2/VEX.128 2x64-bit lane multiply via 3x pmuludq. */
              if (lreg >= 0 && rreg >= 0) {
                x64_movapd(s, t0, (unsigned)lreg);
                x64_pshift_imm(s, 0x73, 2, t0, 32);
                x64_pd_op(s, 0xf4, t0, (unsigned)rreg);
                x64_movapd(s, t1, (unsigned)rreg);
                x64_pshift_imm(s, 0x73, 2, t1, 32);
                x64_pd_op(s, 0xf4, t1, (unsigned)lreg);
                x64_pd_op(s, 0xd4, t0, t1);
                x64_pshift_imm(s, 0x73, 6, t0, 32);
                x64_movapd(s, t1, (unsigned)lreg);
                x64_pd_op(s, 0xf4, t1, (unsigned)rreg);
                x64_pd_op(s, 0xd4, t1, t0);
                x64_movapd(s, dst, t1);
              } else {
                unsigned mem_id = (lreg < 0) ? v->a : v->b;
                unsigned oth_id = (lreg < 0) ? v->b : v->a;
                int mem_sp = (lreg < 0) ? lspill : rspill;
                int32_t mdisp = x64_spill_disp(L, mem_sp);
                unsigned mv = x64_read_xmm(s, f, a, L, mem_id, t0);
                unsigned ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                x64_movapd(s, t0, mv);
                x64_pshift_imm(s, 0x73, 2, t0, 32);
                x64_pd_op(s, 0xf4, t0, ov);
                x64_movapd(s, t1, ov);
                x64_pshift_imm(s, 0x73, 2, t1, 32);
                if (s->use_vex_sse) {
                  x64_vex128_sib_w(s, t1, t1, 5, 0, 1, 1, 0);
                  x64_put(s, 0xf4, 1);
                  x64_mem_disp(s, t1, 5, mdisp);
                } else {
                  x64_pd_op_mem(s, 0xf4, t1, 5, mdisp);
                }
                x64_pd_op(s, 0xd4, t0, t1);
                x64_pshift_imm(s, 0x73, 6, t0, 32);
                ov = x64_read_xmm(s, f, a, L, oth_id, t1);
                x64_movapd(s, t1, ov);
                if (s->use_vex_sse) {
                  x64_vex128_sib_w(s, t1, t1, 5, 0, 1, 1, 0);
                  x64_put(s, 0xf4, 1);
                  x64_mem_disp(s, t1, 5, mdisp);
                } else {
                  x64_pd_op_mem(s, 0xf4, t1, 5, mdisp);
                }
                x64_pd_op(s, 0xd4, t1, t0);
                x64_movapd(s, dst, t1);
              }
            }
            x64_store_result_vec(s, a, L, i, 16u, dst);
            break;
          }
          int is_unary16 = (v->aux == AIR_LANE_FSQRT
                            || v->aux == AIR_LANE_I32_TO_F32 ||
                            v->aux == AIR_LANE_SHL || v->aux == AIR_LANE_SHR ||
                            v->aux == AIR_LANE_ROTL);
          unsigned lhs = x64_read_xmm(s,f,a,L,v->a,dst);
          unsigned rhs = is_unary16 ? lhs : x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
          if (!is_unary16 && dst == rhs && dst != lhs) {
            x64_movapd(s, x64_xmm_tmp1, rhs);
            rhs = x64_xmm_tmp1;
          }
          x64_movapd(s, dst, lhs);
          switch ((unsigned)v->aux) {
            case AIR_LANE_FADD :
            if (v->imm == 4) x64_ps_op(s, 0x58, dst, rhs);
            else x64_pd_op(s, 0x58, dst, rhs);
            break;
            case AIR_LANE_FSUB :
            if (v->imm == 4) x64_ps_op(s, 0x5c, dst, rhs);
            else x64_pd_op(s, 0x5c, dst, rhs);
            break;
            case AIR_LANE_FMUL :
            if (v->imm == 4) x64_ps_op(s, 0x59, dst, rhs);
            else x64_pd_op(s, 0x59, dst, rhs);
            break;
            case AIR_LANE_FDIV :
            if (v->imm == 4) x64_ps_op(s, 0x5e, dst, rhs);
            else x64_pd_op(s, 0x5e, dst, rhs);
            break;
            case AIR_LANE_FMIN :
            if (v->imm == 4) x64_ps_op(s, 0x5d, dst, rhs);
            else x64_pd_op(s, 0x5d, dst, rhs);
            break;
            case AIR_LANE_FMAX :
            if (v->imm == 4) x64_ps_op(s, 0x5f, dst, rhs);
            else x64_pd_op(s, 0x5f, dst, rhs);
            break;
            case AIR_LANE_FSQRT :
            if (v->imm == 4) x64_ps_op(s, 0x51, dst, dst);
            else x64_pd_op(s, 0x51, dst, dst);
            break;
            case AIR_LANE_I32_TO_F32 :
            x64_ps_op(s, 0x5b, dst, dst);
            break;
            case AIR_LANE_SHL :
            case AIR_LANE_SHR : {
              unsigned eb = (unsigned)(v->imm & 0xffu);
              unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
              unsigned sop = eb == 2u ? 0x71u : (eb == 4u ? 0x72u : 0x73u);
              x64_pshift_imm(s, sop, (v->aux == AIR_LANE_SHL) ? 6u : 2u, dst, cnt);
              break;
            }
            case AIR_LANE_ROTL : {
              unsigned eb = (unsigned)(v->imm & 0xffu);
              unsigned cnt = (unsigned)((v->imm >> 8) & 0xffu);
              unsigned sop = (eb == 4u) ? 0x72u : 0x73u;
              x64_movapd(s, x64_xmm_tmp1, dst);
              x64_pshift_imm(s, sop, 6u, dst, cnt);
              x64_pshift_imm(s, sop, 2u, x64_xmm_tmp1, eb * 8u - cnt);
              x64_pd_op(s, 0xeb, dst, x64_xmm_tmp1);
              break;
            }
            case AIR_LANE_MUL :
            if (v->imm == 2) x64_pd_op(s, 0xd5, dst, rhs);
            else if (s->use_vex_sse) {
              x64_vex128_sib_w(s, dst, dst, rhs, 0, 1, 2, 0);
              x64_put(s, 0x40, 1);
              x64_put(s, x64_modrm(dst, rhs), 1);
            } else {
              x64_pd_op38(s, 0x40, dst, rhs);
            }
            break;
            case AIR_LANE_SHUFFLE : {
              unsigned eb = (unsigned)(v->imm & 0xffu);
              unsigned imm8 = (unsigned)((v->imm >> 8) & 0xffu);
              if (eb == 4u) x64_ps_op_imm(s, 0xc6, dst, rhs, imm8);
              else x64_pd_op_imm(s, 0xc6, dst, rhs, imm8);
              break;
            }
            case AIR_LANE_ADD : {
              static const uint8_t code[4] = {0xfc, 0xfd, 0xfe, 0xd4};
              x64_pd_op(s, code[__builtin_ctz((unsigned)v->imm)], dst, rhs);
              break;
            }
            case AIR_LANE_SUB : {
              static const uint8_t code[4] = {0xf8, 0xf9, 0xfa, 0xfb};
              x64_pd_op(s, code[__builtin_ctz((unsigned)v->imm)], dst, rhs);
              break;
            }
            case AIR_LANE_AND : x64_pd_op(s, 0xdb, dst, rhs);
            break;
            case AIR_LANE_ANDN : x64_pd_op(s, 0xdf, dst, rhs);
            break;
            case AIR_LANE_OR : x64_pd_op(s, 0xeb, dst, rhs);
            break;
            case AIR_LANE_XOR : x64_pd_op(s, 0xef, dst, rhs);
            break;
            case AIR_LANE_UNPACKLO :
            if (v->imm == 4) x64_ps_op(s, 0x14, dst, rhs);
            else x64_pd_op(s, 0x14, dst, rhs);
            break;
            case AIR_LANE_UNPACKHI :
            if (v->imm == 4) x64_ps_op(s, 0x15, dst, rhs);
            else x64_pd_op(s, 0x15, dst, rhs);
            break;
            default : s->failed = 1;
            break;
          }
          x64_store_result_vec(s, a, L, i, 16u, dst);
          break;
        }
        case AIR_V128_SPLAT_RR : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned vb = air_val_vec_bytes(v);
          if (vb == 64u) {
            if (air_is_xmm_type(f->v[v->a].type)) {
              unsigned src_xmm = x64_read_xmm(s,f,a,L,v->a,dst);
              /* Pure AVX-512F vbroadcastss (0F38.W0 18) / vbroadcastsd (0F38.W1 19). */
              x64_zmm_op(s,dst,0,src_xmm,1,2,v->imm==8?1u:0u,v->imm==8?0x19u:0x18u);
            } else {
              unsigned g = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
              /* Pure AVX-512F vpbroadcastd/q zmm, r32/r64 (0F38.W0/W1 7C). */
              x64_zmm_op(s,dst,0,g,1,2,v->imm==8?1u:0u,0x7c);
            }
            x64_store_result_vec(s,a,L,i,64u,dst);
            break;
          }
          if (vb == 32u) {
            unsigned src_xmm;
            if (air_is_xmm_type(f->v[v->a].type)) {
              src_xmm = x64_read_xmm(s,f,a,L,v->a,dst);
            } else {
              unsigned g = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
              x64_movq_i2f(s,dst,g,1); /* VEX vmovq avoids AVX-SSE transition */
              src_xmm = dst;
            }
            /* AVX2 vpbroadcast{b,w,d,q} ymm, xmm (0F38: 78,79,58,59). */
            unsigned bop = v->imm == 1 ? 0x78u : v->imm == 2
                ? 0x79u : v->imm == 4 ? 0x58u : 0x59u;
            x64_ymm_op38(s,dst,0,src_xmm,1,bop);
            x64_store_result_vec(s,a,L,i,32u,dst);
            break;
          }
          if (air_is_xmm_type(f->v[v->a].type)) {
            unsigned src = x64_read_xmm(s,f,a,L,v->a,dst);
            if (v->imm == 8) {
              if (s->use_vex_sse) {
                x64_vex128_sib_w(s, dst, src, src, 0, 1, 1, 0);
                x64_put(s, 0x14, 1); /* vunpcklpd dst, src, src */
                x64_put(s, x64_modrm(dst, src), 1);
              } else {
                x64_movapd(s,dst,src);
                x64_pd_op(s, 0x14, dst, dst); /* unpcklpd */
              }
            } else {
              x64_pd_op_imm(s, 0x70, dst, src, 0x00); /* (v)pshufd dst, src, 0 */
            }
          } else {
            unsigned src = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
            x64_movq_i2f(s,dst,src,f->use_avx);
            if (v->imm == 8) {
              x64_pd_op(s, 0x6c, dst, dst); /* punpcklqdq */
            } else {
              if (v->imm == 1) x64_pd_op(s, 0x60, dst, dst); /* punpcklbw */
              if (v->imm <= 2) x64_pd_op(s, 0x61, dst, dst); /* punpcklwd */
              x64_pd_op_imm(s, 0x70, dst, dst, 0x00); /* pshufd 0 */
            }
          }
          x64_store_result_vec(s, a, L, i, 16u, dst);
          break;
        }
        case AIR_V256_FMADD_RR : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : x64_xmm_tmp0;
          unsigned vb = air_val_vec_bytes(v);
          if (v->aux == AIR_LANE_FMA_EXACT) {
            /* Always fused, even when the allocator spilled all three values.
           * Reserved XMM14/15 hold multiplier operands; the addend is a
           * register or the genuine spill home. The result is moved only
           * after the fused operation, so aliasing allocated input homes is safe. */
            if ((vb != 16u && vb != 32u) || !(f->target_features&AIR_FEATURE_FMA3)) {
              s->failed = 1;
              break;
            }
            unsigned m1 = x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
            unsigned m2 = x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
            int cr = -1, cs = -1, dr, ds;
            int fold = i == vec_mem_at;
            if (!fold)x64_selected_home(s,a,L,v->c,0,&cr,&cs);
            x64_selected_home(s,a,L,i,1,&dr,&ds);
            if (!fold&&cr<0&&cs<0) {
              s->failed = 1;
              break;
            }
            unsigned acc = dr >= 0 && (unsigned)dr != m2
                && dr != cr ? (unsigned)dr : x64_xmm_tmp0;
            x64_vec_mov(s,vb,acc,m1);
            unsigned add = fold ? vec_base : cr >= 0 ? (unsigned)cr : 5u;
            unsigned w = v->imm == 8;
            if (vb==32u)x64_vex256_map_w(s,acc,m2,add,1,2,w);
            else x64_vex128_sib_w(s,acc,m2,add,0,1,2,w);
            x64_put(s,0xa8,1); /* vfmadd213ps/pd */
            if (fold)x64_mem_disp(s,acc,add,0);
            else if (cr>=0)x64_put(s,x64_modrm(acc,add),1);
            else x64_mem_disp(s,acc,5,x64_spill_disp(L,cs));
            x64_store_result_vec(s,a,L,i,vb,acc);
            break;
          }
          if (v->aux == AIR_LANE_BLENDV) {
            if (vb != 32u) {
              s->failed = 1;
              break;
            }
            int b_reg, b_spill;
            x64_selected_home(s, a, L, v->b, 0, &b_reg, &b_spill);
            unsigned lhs = x64_read_xmm(s, f, a, L, v->a, x64_xmm_tmp0);
            unsigned msk = x64_read_xmm(s, f, a, L, v->c, x64_xmm_tmp1);
            uint8_t bop = (v->imm == 8) ? 0x4bu : 0x4au; /* vblendvpd / vblendvps */
            if (b_reg >= 0) {
              unsigned rhs = (unsigned)b_reg;
              x64_vex256_map_w(s, dst, lhs, rhs, 1, 3, 0);
              x64_put(s, bop, 1);
              x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (rhs & 7u)), 1);
              x64_put(s, (uint8_t)(msk << 4), 1);
            } else {
              x64_vex256_map_w(s, dst, lhs, 5 /* rbp */, 1, 3, 0);
              x64_put(s, bop, 1);
              x64_mem_disp(s, dst, 5 /* rbp */, x64_spill_disp(L, b_spill));
              x64_put(s, (uint8_t)(msk << 4), 1);
            }
            x64_store_result_vec(s, a, L, i, 32u, dst);
            break;
          }
          unsigned pp = (v->imm == 4) ? 0u : 1u;
          unsigned w = (v->imm == 8) ? 1u : 0u;
          if (i == vec_mem_at) {
            /* Fold adjacent unaligned vector load into vfmadd231{ps,pd} dst, reg, [base]. */
            unsigned other = (v->b == i - 1u) ? v->a : v->b;
            unsigned oreg = (unsigned)x64_optional_reg(L, a, other, i);
            unsigned creg = (unsigned)x64_optional_reg(L, a, v->c, i);
            x64_vec_mov(s, vb, dst, creg);
            if (vb == 64u) {
              x64_evex512(s, dst, oreg, vec_base, 1, 2, w);
              x64_put(s, 0xb8, 1);
              x64_evex_mem_disp(s, dst, vec_base, 0);
            } else {
              x64_vex256_map_w(s, dst, oreg, vec_base, 1, 2, w);
              x64_put(s, 0xb8, 1);
              x64_mem_disp(s, dst, vec_base, 0);
            }
            x64_store_result_vec(s, a, L, i, vb, dst);
            break;
          }
          unsigned m1 = x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
          unsigned m2 = x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
          int c_reg, c_spill;
          x64_selected_home(s,a,L,v->c,0,&c_reg,&c_spill);
          if (vb == 64u) {
            /* Pure AVX-512F EVEX.512 vfmadd231{ps,pd} / vfmadd132{ps,pd}. */
            if (a->reg[i] >= 0 && dst != m1 && dst != m2) {
              unsigned acc = x64_read_xmm(s,f,a,L,v->c,dst);
              x64_vmovapd_zmm(s,dst,acc);
              x64_zmm_op(s,dst,m1,m2,1,2,w,0xb8);
            } else if (a->reg[i] >= 0 && c_reg >= 0 && dst == m1 && dst != m2) {
              x64_zmm_op(s,dst,(unsigned)c_reg,m2,1,2,w,0x98);
            } else if (a->reg[i] >= 0 && c_reg >= 0 && dst == m2 && dst != m1) {
              x64_zmm_op(s,dst,(unsigned)c_reg,m1,1,2,w,0x98);
            } else {
              x64_zmm_op(s,x64_xmm_tmp0,m1,m2,pp,1,w,0x59);
              unsigned acc = x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
              x64_zmm_op(s,dst,x64_xmm_tmp0,acc,pp,1,w,0x58);
            }
            x64_store_result_vec(s,a,L,i,64u,dst);
            break;
          }
          if ((f->target_features & AIR_FEATURE_FMA3) && a->reg[i] >= 0) {
            if (dst != m1 && dst != m2) {
              unsigned acc = x64_read_xmm(s,f,a,L,v->c,dst);
              x64_vmovapd(s,dst,acc);
              /* vfmadd231{ps,pd} dst, m1, m2 -> dst = m1 * m2 + dst */
              x64_vex256_map_w(s,dst,m1,m2,1,2,w);
              x64_put(s,0xb8,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(m2&7u)),1);
            } else if (c_reg >= 0 && dst == m1 && dst != m2) {
              /* vfmadd132{ps,pd} dst, c, m2 -> dst = dst * m2 + c */
              x64_vex256_map_w(s,dst,(unsigned)c_reg,m2,1,2,w);
              x64_put(s,0x98,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(m2&7u)),1);
            } else if (c_reg >= 0 && dst == m2 && dst != m1) {
              x64_vex256_map_w(s,dst,(unsigned)c_reg,m1,1,2,w);
              x64_put(s,0x98,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(m1&7u)),1);
            } else {
              x64_ymm_op(s,x64_xmm_tmp0,m1,m2,pp,0x59);
              unsigned acc = x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
              x64_ymm_op(s,dst,x64_xmm_tmp0,acc,pp,0x58);
            }
          } else {
            x64_ymm_op(s,x64_xmm_tmp0,m1,m2,pp,0x59);
            unsigned acc = x64_read_xmm(s,f,a,L,v->c,x64_xmm_tmp1);
            x64_ymm_op(s,dst,x64_xmm_tmp0,acc,pp,0x58);
          }
          x64_store_result_vec(s,a,L,i,32u,dst);
          break;
        }
        case AIR_VEC_CMP_MASK : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned lhs = x64_read_xmm(s,f,a,L,v->a,x64_xmm_tmp0);
          unsigned rhs = x64_read_xmm(s,f,a,L,v->b,x64_xmm_tmp1);
          unsigned cc = (unsigned)v->aux & 15u;
          int is_fp = ((unsigned)v->aux &(unsigned)AIR_CMP_MASK_FP) != 0;
          unsigned vb = air_val_vec_bytes(&f->v[v->a]);
          if (vb == 64u) {
            /* Pure AVX-512F vcmp{ps,pd} / vpcmp{d,q} into opmask k1 + kmovw dst, k1. */
            unsigned w = (v->imm == 8) ? 1u : 0u;
            if (is_fp) {
              static const uint8_t pred[6] = {0x00, 0x04, 0x01, 0x02, 0x0e,
                0x0d};
              unsigned pp = (v->imm == 4) ? 0u : 1u;
              x64_zmm_op_imm(s,1 /*k1*/,lhs,rhs,pp,1,w,0xc2,pred[cc]);
            } else {
              /* EVEX vpcmp{d,q} imm8: 0=EQ, 1=LT, 2=LE, 4=NE, 5=NLT(GE), 6=NLE(GT). */
              static const uint8_t ipred[6] = {0, 4, 1, 2, 6, 5};
              x64_zmm_op_imm(s,1 /*k1*/,lhs,rhs,1,3,w,0x1f,ipred[cc]);
            }
            x64_kmovw_r_k1(s,dst);
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (vb == 32u) {
            if (is_fp) {
              static const uint8_t pred[6] = {0x00, 0x04, 0x01, 0x02, 0x0e,
                0x0d};
              unsigned pp = (v->imm == 4) ? 0u : 1u;
              x64_ymm_op_imm(s,x64_xmm_tmp0,lhs,rhs,pp,0xc2,pred[cc]);
              x64_vex256(s,dst,0,x64_xmm_tmp0,pp);
              x64_put(s,0x50,1);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
            } else {
              int inv = 0;
              unsigned l = lhs, r = rhs;
              int is_eq = (cc == AIR_CC_EQ || cc == AIR_CC_NE);
              if (cc==AIR_CC_NE) inv = 1;
              else if (cc==AIR_CC_SLT) {
                l = rhs;
                r = lhs;
              }
              else if (cc==AIR_CC_SGE) {
                l = rhs;
                r = lhs;
                inv = 1;
              }
              else if (cc==AIR_CC_SLE) {
                inv = 1;
              }
              if (is_eq) {
                if (v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,l,r,1,0x74u+(unsigned)__builtin_ctz((unsigned)v->imm));
                else x64_ymm_op38(s,x64_xmm_tmp0,l,r,1,0x29);
              } else {
                if (v->imm<=4) x64_ymm_op(s,x64_xmm_tmp0,l,r,1,0x64u+(unsigned)__builtin_ctz((unsigned)v->imm));
                else x64_ymm_op38(s,x64_xmm_tmp0,l,r,1,0x37);
              }
              if (v->imm == 8) {
                x64_vex256(s,dst,0,x64_xmm_tmp0,1);
                x64_put(s,0x50,1);
                x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
                if (inv) {
                  x64_put_rex_opt(s,0,0,0,dst);
                  x64_put(s,0x83,1);
                  x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
                  x64_put(s,0x0f,1);
                }
              } else if (v->imm == 4) {
                x64_vex256(s,dst,0,x64_xmm_tmp0,0);
                x64_put(s,0x50,1);
                x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
                if (inv) {
                  x64_put_rex_opt(s,0,0,0,dst);
                  x64_put(s,0x81,1);
                  x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
                  x64_put(s,0xffu,4);
                }
              } else {
                x64_vex256(s,dst,0,x64_xmm_tmp0,1);
                x64_put(s,0xd7,1);
                x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
                if (inv) {
                  x64_put_rex_opt(s,0,0,0,dst);
                  x64_put(s,0xf7,1);
                  x64_put(s,(uint8_t)(0xd0u|(dst&7u)),1);
                }
              }
            }
            x64_store_result_gpr(s,a,L,i,dst);
            break;
          }
          if (is_fp) {
            static const uint8_t pred[6] = {0x00, 0x04, 0x01, 0x02, 0x0e, 0x0d};
            x64_movapd(s,x64_xmm_tmp0,lhs);
            if (v->imm == 8) {
              x64_pd_op_imm(s,0xc2,x64_xmm_tmp0,rhs,pred[cc]);
              x64_put(s,0x66,1);
              x64_put_rex_opt(s,0,dst,0,x64_xmm_tmp0);
              x64_put(s,0x500f,2);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
            } else {
              x64_put_rex_opt(s,0,x64_xmm_tmp0,0,rhs);
              x64_put(s,0xc20f,2);
              x64_put(s,(uint8_t)(0xc0u|((x64_xmm_tmp0&7u)<<3)|(rhs&7u)),1);
              x64_put(s,pred[cc],1);
              x64_put_rex_opt(s,0,dst,0,x64_xmm_tmp0);
              x64_put(s,0x500f,2);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(x64_xmm_tmp0&7u)),1);
            }
          } else {
            int inv = 0;
            unsigned l = lhs, r = rhs;
            int is_eq = (cc == AIR_CC_EQ || cc == AIR_CC_NE);
            if (cc==AIR_CC_NE) inv = 1;
            else if (cc==AIR_CC_SLT) {
              l = rhs;
              r = lhs;
            }
            else if (cc==AIR_CC_SGE) {
              l = rhs;
              r = lhs;
              inv = 1;
            }
            else if (cc==AIR_CC_SLE) {
              inv = 1;
            }
            if (l == x64_xmm_tmp1) {
              x64_movapd(s,x64_xmm_tmp0,l);
              l = x64_xmm_tmp0;
            } else if (r == x64_xmm_tmp0) {
              x64_movapd(s,x64_xmm_tmp1,r);
              r = x64_xmm_tmp1;
              x64_movapd(s,x64_xmm_tmp0,l);
              l = x64_xmm_tmp0;
            } else {
              x64_movapd(s,x64_xmm_tmp0,l);
              l = x64_xmm_tmp0;
            }
            unsigned opc = (is_eq ? 0x74u : 0x64u) +(unsigned)__builtin_ctz((unsigned)v->imm);
            x64_pd_op(s,opc,l,r);
            if (v->imm == 4) {
              x64_put_rex_opt(s,0,dst,0,l);
              x64_put(s,0x500f,2);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(l&7u)),1);
              if (inv) {
                x64_put_rex_opt(s,0,0,0,dst);
                x64_put(s,0x83,1);
                x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
                x64_put(s,0x0f,1);
              }
            } else {
              x64_put(s,0x66,1);
              x64_put_rex_opt(s,0,dst,0,l);
              x64_put(s,0xd70f,2);
              x64_put(s,(uint8_t)(0xc0u|((dst&7u)<<3)|(l&7u)),1);
              if (inv) {
                x64_put_rex_opt(s,0,0,0,dst);
                x64_put(s,0x81,1);
                x64_put(s,(uint8_t)(0xf0u|(dst&7u)),1);
                x64_put(s,0xffffu,4);
              }
            }
          }
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_V128_CMP : {
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned lhs = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned rhs = x64_read_gpr(s,f,a,L,v->c,L->tmp2);
          unsigned x = x64_xmm_tmp0, y = x64_xmm_tmp1;
          x64_movdqu_ldst(s,x,lhs,0,0);
          x64_movdqu_ldst(s,y,rhs,0,0);
          if (v->aux<3)x64_pd_op(s,0x74+v->aux,x,y); /* PCMPEQ{B,W,D} */
          else if (v->aux<6) {
            /* Signed a >= b is the bitwise complement of b > a. */
            x64_pd_op(s,0x64+v->aux-3,y,x);
            x64_pd_op(s,0x76,x,x);
            x64_pd_op(s,0xef,y,x);
            x = y;
          } else if (v->aux<9) {
            x64_pd_op(s,0x64+v->aux-6,x,y); /* PCMPGT{B,W,D} */
          } else if (v->aux==9) {
            x64_pd_op(s,0x76,x,y); /* pcmpeqd */
            x64_pd_op_imm(s,0x70,y,x,0xb1); /* pshufd swap 32b halves */
            x64_pd_op(s,0xdb,x,y); /* pand */
          } else {
            s->failed = 1;
            break;
          }
          x64_movdqu_ldst(s,x,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_V128_MOVEMASK : {
          unsigned dst = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned src = x64_read_gpr(s,f,a,L,v->a,L->tmp1);
          unsigned xmm = x64_xmm_tmp0;
          x64_movdqu_ldst(s,xmm,src,0,0);
          x64_put(s,0x66,1);
          x64_put_rex_opt(s,0,dst,0,xmm);
          x64_put(s,0xd70f,2);
          x64_put(s,x64_modrm(dst,xmm),1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_X64_V128_MOVNTDQ : {
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned xmm = x64_xmm_tmp0;
          x64_movdqu_ldst(s,xmm,src,0,0);
          x64_put(s,0x66,1);
          x64_put_rex_opt(s,0,xmm,0,dst);
          x64_put(s,0xe70f,2); /* MOVNTDQ %xmm,(dst) */
          x64_mem_disp(s,xmm,dst,0);
          break;
        }
        case AIR_X64_V128_SHR_BYTES : {
          unsigned dst = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          unsigned src = x64_read_gpr(s,f,a,L,v->b,L->tmp1);
          unsigned xmm = x64_xmm_tmp0;
          x64_movdqu_ldst(s,xmm,src,0,0);
          x64_put(s,0x66,1);
          x64_put_rex_opt(s,0,0,0,xmm);
          x64_put(s,0x730f,2);
          x64_put(s,x64_modrm(3,xmm),1); /* PSRLDQ /3 */
          x64_put(s,(unsigned)v->aux,1);
          x64_movdqu_ldst(s,xmm,dst,0,1);
          x64_store_result_gpr(s,a,L,i,dst);
          break;
        }
        case AIR_MEMCPY_SMALL : {
          const X64AddrPlan *ap0 = x64_addr_plan_at(L, i, 0);
          const X64AddrPlan *ap1 = x64_addr_plan_at(L, i, 1);
          if (v->imm == 1 || v->imm == 2 || v->imm == 4 || v->imm == 8) {
            int rdata = 0;
            int64_t rextra = 0;
            if (x64_rip_data_is_direct(f, a, L, b, i, NULL, &rdata, &rextra)) {
              unsigned site = x64_load_rip(s, L->tmp0, (int)v->imm, 0);
              if (!x64_record_blob_ref(off, site, rdata, rextra, 0)) return 0;
              int32_t ddisp = 0;
              unsigned dst_b;
              int dst_i = -1;
              unsigned dst_sc = 0;
              if (ap0 && !ap0->is_lea) {
                if (ap0->base == X64_ADDR_FRAME_BASE) {
                  int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap0->disp;
                  if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
                  dst_b = 5;
                  ddisp = (int32_t)fd;
                } else {
                  dst_b = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
                  ddisp = ap0->disp;
                }
                if (ap0->index != X64_ADDR_NONE) {
                  dst_i = (ap0->index == ap0->base) ? (int)dst_b
                  : (int)x64_read_gpr(s, f, a, L, ap0->index, L->tmp2);
                  dst_sc = ap0->scale;
                }
              } else {
                dst_b = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
              }
              if (dst_i < 0)
              x64_store_mem(s, dst_b, ddisp, L->tmp0, (int)v->imm);
              else
              x64_store_scaled_disp(s, dst_b, (unsigned)dst_i, dst_sc, L->tmp0, (int)v->imm, ddisp);
              break;
            }
          }
          /* 8-byte copy whose src hits L->rbp_cache: skip the redundant load! */
          if (v->imm == 8 && !L->leaf_noframe && L->rbp_cache &&
            s->len == L->rbp_cache->end) {
            int src_is_rbp = 0;
            int32_t sdisp_c = 0;
            if (ap1 && !ap1->is_lea && ap1->index == X64_ADDR_NONE &&
              ap1->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap1->disp;
              if (fd >= INT32_MIN && fd + 8 <= INT32_MAX) {
                src_is_rbp = 1;
                sdisp_c = (int32_t)fd;
              }
            } else if (!ap1 && v->b < f->nv && f->v[v->b].op == AIR_FRAME_ADDR) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)f->v[v->b].imm;
              if (fd >= INT32_MIN && fd + 8 <= INT32_MAX) {
                src_is_rbp = 1;
                sdisp_c = (int32_t)fd;
              }
            }
            if (src_is_rbp && sdisp_c == L->rbp_cache->disp) {
              unsigned cval = L->rbp_cache->reg;
              if (cval == L->tmp1 || cval == L->tmp2) {
                x64_mov(s, L->tmp0, cval);
                cval = L->tmp0;
              }
              int32_t ddisp = 0;
              unsigned dst_b;
              int dst_i = -1;
              unsigned dst_sc = 0;
              if (ap0 && !ap0->is_lea) {
                if (ap0->base == X64_ADDR_FRAME_BASE) {
                  int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap0->disp;
                  if (fd < INT32_MIN || fd + 8 > INT32_MAX) return 0;
                  dst_b = 5;
                  ddisp = (int32_t)fd;
                } else {
                  dst_b = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
                  ddisp = ap0->disp;
                }
                if (ap0->index != X64_ADDR_NONE) {
                  dst_i = (ap0->index == ap0->base) ? (int)dst_b
                  : (int)x64_read_gpr(s, f, a, L, ap0->index, L->tmp2);
                  dst_sc = ap0->scale;
                }
              } else if (v->a < f->nv && f->v[v->a].op == AIR_FRAME_ADDR) {
                int64_t fd =
                    (int64_t)L->frame_base_disp +(int64_t)f->v[v->a].imm;
                if (fd < INT32_MIN || fd + 8 > INT32_MAX) return 0;
                dst_b = 5;
                ddisp = (int32_t)fd;
              } else {
                dst_b = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
              }
              if (dst_i < 0) {
                x64_store_mem(s, dst_b, ddisp, cval, 8);
                if (dst_b == 5) {
                  L->rbp_cache->end = s->len;
                  L->rbp_cache->disp = ddisp;
                  L->rbp_cache->reg = (uint8_t)cval;
                }
              } else {
                x64_store_scaled_disp(s, dst_b, (unsigned)dst_i, dst_sc, cval, 8, ddisp);
              }
              break;
            }
          }
          int has_sib = (ap0 && !ap0->is_lea && ap0->index != X64_ADDR_NONE) ||
          (ap1 && !ap1->is_lea && ap1->index != X64_ADDR_NONE);
          if (has_sib && (v->imm == 1 || v->imm == 2 || v->imm == 4 || v->imm == 8 ||
                        (!f->x64_no_sse && v->imm == 16))) {
            /* Single-chunk copy: load src completely before resolving dst,
           * so both src and dst can freely use L->tmp1/L->tmp2 for SIB. */
            int32_t sdisp = 0, ddisp = 0;
            unsigned src_b, dst_b;
            int src_i = -1, dst_i = -1;
            unsigned src_sc = 0, dst_sc = 0;
            if (ap1 && !ap1->is_lea) {
              if (ap1->base == X64_ADDR_FRAME_BASE) {
                int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap1->disp;
                if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
                src_b = 5;
                sdisp = (int32_t)fd;
              } else {
                src_b = x64_read_gpr(s, f, a, L, ap1->base, L->tmp1);
                sdisp = ap1->disp;
              }
              if (ap1->index != X64_ADDR_NONE) {
                src_i = (ap1->index == ap1->base) ? (int)src_b
                : (int)x64_read_gpr(s, f, a, L, ap1->index, L->tmp2);
                src_sc = ap1->scale;
              }
            } else {
              src_b = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
            }
            if (v->imm == 16) {
              x64_vec_load_scaled_disp(s, 16, x64_xmm_tmp0, src_b, src_i, src_sc, sdisp);
            } else if (src_i < 0) {
              x64_load_mem(s, L->tmp0, src_b, sdisp, (int)v->imm, 0);
            } else {
              x64_load_scaled_disp(s, L->tmp0, src_b, (unsigned)src_i, src_sc, (int)v->imm, 0, sdisp);
            }
            if (ap0 && !ap0->is_lea) {
              if (ap0->base == X64_ADDR_FRAME_BASE) {
                int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap0->disp;
                if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
                dst_b = 5;
                ddisp = (int32_t)fd;
              } else {
                dst_b = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
                ddisp = ap0->disp;
              }
              if (ap0->index != X64_ADDR_NONE) {
                dst_i = (ap0->index == ap0->base) ? (int)dst_b
                : (int)x64_read_gpr(s, f, a, L, ap0->index, L->tmp2);
                dst_sc = ap0->scale;
              }
            } else {
              dst_b = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
            }
            if (v->imm == 16) {
              x64_vec_store_scaled_disp(s, 16, x64_xmm_tmp0, dst_b, dst_i, dst_sc, ddisp);
            } else if (dst_i < 0) {
              x64_store_mem(s, dst_b, ddisp, L->tmp0, (int)v->imm);
            } else {
              x64_store_scaled_disp(s, dst_b, (unsigned)dst_i, dst_sc, L->tmp0, (int)v->imm, ddisp);
            }
            break;
          }
          int32_t ddisp = 0, sdisp = 0;
          unsigned dst, src;
          if (ap0 && !ap0->is_lea) {
            if (ap0->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap0->disp;
              if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
              dst = 5;
              ddisp = (int32_t)fd;
            } else {
              dst = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
              ddisp = ap0->disp;
            }
          } else {
            dst = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          }
          if (ap1 && !ap1->is_lea) {
            if (ap1->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap1->disp;
              if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
              src = 5;
              sdisp = (int32_t)fd;
            } else {
              src = x64_read_gpr(s, f, a, L, ap1->base, L->tmp2);
              sdisp = ap1->disp;
            }
          } else {
            src = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
          }
          /* One unaligned 32-byte load sees the complete source before the
           * store (including overlaps). The reserved vector scratch is
           * already in this opcode's clobber contract; x64_op_uses_ymm
           * accounts for the transition at subsequent ABI boundaries. */
          if (!AIR_X64_WIN64 && f->is_aot && f->heavy_opt && f->use_avx && !f->x64_no_sse &&
              (f->target_features & AIR_FEATURE_AVX2) && v->imm == 32) {
            x64_ymm_load(s,x64_xmm_tmp0,src,sdisp);
            x64_ymm_store(s,x64_xmm_tmp0,dst,ddisp);
            break;
          }
          x64_memcpy_small_disp(s, dst, ddisp, src, sdisp, L->tmp0, x64_xmm_tmp0, x64_xmm_tmp1,
                              (size_t)v->imm, !f->x64_no_sse);
          break;
        }
        case AIR_MEMSET_SMALL : {
          const X64AddrPlan *ap0 = x64_addr_plan_at(L, i, 0);
          int32_t ddisp = 0;
          unsigned dst;
          if (ap0 && !ap0->is_lea) {
            if (ap0->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap0->disp;
              if (fd < INT32_MIN || fd + (int64_t)v->imm > INT32_MAX) return 0;
              dst = 5;
              ddisp = (int32_t)fd;
            } else {
              dst = x64_read_gpr(s, f, a, L, ap0->base, L->tmp1);
              ddisp = ap0->disp;
            }
          } else {
            dst = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          }
          x64_memset_small_disp(s, dst, ddisp, L->tmp0, x64_xmm_tmp0, (size_t)v->imm,
                              (unsigned)v->aux, !f->x64_no_sse);
          break;
        }
        case AIR_MEMCMP_SMALL : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned lhs = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
          unsigned rhs = x64_read_gpr(s, f, a, L, v->b, L->tmp2);
          if (!f->x64_no_sse && (f->target_features & AIR_FEATURE_AVX2) && v->imm >= 32 && v->imm <= 128) {
            x64_memcmp_avx2(s,out,lhs,rhs,x64_xmm_tmp0,x64_xmm_tmp1,(unsigned)v->imm);
            x64_store_result_gpr(s,a,L,i,out);
            break;
          }
          /* Need 2 temps distinct from lhs/rhs; push/pop if needed, or copy lhs/rhs to stack */
          if (lhs == L->tmp0 || rhs == L->tmp0) {
            /* tmp0 is reserved so lhs/rhs can never be tmp0 */
          }
          /* Use tmp0 as t1, and pick acc distinct from lhs, rhs, tmp0 */
          unsigned acc = L->tmp1;
          if (acc == lhs || acc == rhs) acc = L->tmp2;
          if (acc == lhs || acc == rhs) {
            /* Spill rhs to tmp? Push/pop RAX if tmp0 != 0, or use RDX(2) */
            unsigned save_r = 2;
            if (save_r == lhs || save_r == rhs || save_r == L->tmp0) save_r = 1;
            if (save_r == lhs || save_r == rhs || save_r == L->tmp0) save_r = 6;
            x64_push(s, save_r);
            x64_memcmp_small(s, out, lhs, rhs, L->tmp0, save_r, (size_t)v->imm);
            x64_pop(s, save_r);
          } else {
            x64_memcmp_small(s, out, lhs, rhs, L->tmp0, acc, (size_t)v->imm);
          }
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_MEMCHR : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[7], nt = 0, pushed[5], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 7; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 7) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[1]);
          unsigned sn = x64_read_gpr(s, f, a, L, v->b, t[2]);
          /* Stage the sources so a source register reused as a temp is safe. */
          x64_push(s, sa);
          x64_push(s, sc);
          x64_push(s, sn);
          x64_pop(s, t[2]);
          x64_pop(s, t[1]);
          x64_pop(s, t[0]);
          x64_memchr(s, out, t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_STRLEN : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[6], nt = 0, pushed[4], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 6; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 6) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          x64_push(s, sa);
          x64_pop(s, t[0]);
          x64_strlen(s, out, t[0], t[1], t[2], t[3], t[4], t[5]);
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_POPCNT : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          if (f->target_features & AIR_FEATURE_X64_POPCNT) {
            x64_popcnt64(s, out, sa);
          } else {
            unsigned t1 = L->tmp1, t2 = L->tmp2;
            if (out == t1) t1 = L->tmp0;
            if (out == t2) t2 = L->tmp0;
            x64_popcnt64_swar(s, out, sa, t1, t2);
          }
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_GF2P8AFFINE : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          if ((f->target_features & AIR_FEATURE_X64_GFNI) && !f->x64_no_sse) {
            unsigned sa = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
            unsigned sb = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
            x64_gf2p8affine_hw(s, out, sa, sb, (uint8_t)(v->imm & 0xffu));
          } else {
            unsigned t[6], nt = 0, pushed[4], np = 0;
            unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
            for (unsigned j = 0; j < 3; j++)
            if (pool[j] != out) t[nt++] = pool[j];
            unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
            for (unsigned j = 0; j < 7 && nt < 6; j++) {
              unsigned r = cand[j];
              if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
                pushed[np++] = r;
                x64_push(s, r);
                t[nt++] = r;
              }
            }
            if (nt < 6) {
              s->failed = 1;
              break;
            }
            unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
            unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
            x64_push(s, sa);
            x64_push(s, sb);
            x64_pop(s, t[1]);
            x64_pop(s, t[0]);
            x64_gf2p8affine_sw(s, out, t[0], t[1], t[2], t[3], t[4], t[5],
                             (uint8_t)(v->imm & 0xffu));
            for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          }
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_BYTE_XLAT : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[4], nt = 0, pushed[3], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 4; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 4) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[2]);
          x64_push(s, sa);
          x64_push(s, sb);
          x64_push(s, sc);
          x64_pop(s, t[2]);
          x64_pop(s, t[1]);
          x64_pop(s, t[0]);
          x64_byte_xlat(s, out, t[0], t[1], t[2], t[3]);
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_BYTE_SCAN_LUT : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[3], nt = 0, pushed[2], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 3; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 3) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          x64_push(s, sa);
          x64_push(s, sb);
          x64_pop(s, t[1]);
          x64_pop(s, t[0]);
          x64_byte_scan_lut(s, out, t[0], t[1], t[2]);
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_CLMUL : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          if ((f->target_features & AIR_FEATURE_X64_PCLMUL) && !f->x64_no_sse) {
            unsigned sa = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
            unsigned sb = x64_read_gpr(s, f, a, L, v->b, L->tmp1);
            x64_clmul_hw(s, out, sa, sb, v->aux != 0);
          } else {
            unsigned t[3], nt = 0, pushed[2], np = 0;
            unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
            for (unsigned j = 0; j < 3; j++)
            if (pool[j] != out) t[nt++] = pool[j];
            unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
            for (unsigned j = 0; j < 7 && nt < 3; j++) {
              unsigned r = cand[j];
              if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
                pushed[np++] = r;
                x64_push(s, r);
                t[nt++] = r;
              }
            }
            if (nt < 3) {
              s->failed = 1;
              break;
            }
            unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
            unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
            x64_push(s, sa);
            x64_push(s, sb);
            x64_pop(s, t[1]);
            x64_pop(s, t[0]);
            x64_clmul_sw(s, out, t[0], t[1], t[2], v->aux != 0);
            for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          }
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_CUSE : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[7], nt = 0, pushed[5], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[8] = {3, 12, 13, 14, 15, 6, 7, 2};
          for (unsigned j = 0; j < 8 && nt < 7; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 7) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[2]);
          x64_push(s, sa);
          x64_push(s, sb);
          x64_push(s, sc);
          x64_pop(s, t[2]);
          x64_pop(s, t[1]);
          x64_pop(s, t[0]);
          x64_cuse(s, out, t[0], t[1], t[2], t[3], t[4], t[5], t[6],
                 (uint8_t)(v->imm & 0xffu));
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_STRCPY : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[3], nt = 0, pushed[2], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[7] = {3, 12, 13, 14, 15, 6, 7};
          for (unsigned j = 0; j < 7 && nt < 3; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 3) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          x64_push(s, sa);
          x64_push(s, sb);
          x64_pop(s, t[1]);
          x64_pop(s, t[0]);
          x64_strcpy(s, out, t[0], t[1], t[2]);
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_BLIT_KEY8 : {
          unsigned out = a->reg[i] >= 0 ? (unsigned)a->reg[i] : L->tmp0;
          unsigned t[4], nt = 0, pushed[3], np = 0;
          unsigned pool[3] = {L->tmp0, L->tmp1, L->tmp2};
          for (unsigned j = 0; j < 3; j++)
          if (pool[j] != out) t[nt++] = pool[j];
          unsigned cand[8] = {3, 12, 13, 14, 15, 6, 7, 2};
          for (unsigned j = 0; j < 8 && nt < 4; j++) {
            unsigned r = cand[j];
            if (r != out && r != L->tmp0 && r != L->tmp1 && r != L->tmp2) {
              pushed[np++] = r;
              x64_push(s, r);
              t[nt++] = r;
            }
          }
          if (nt < 4) {
            s->failed = 1;
            break;
          }
          unsigned sa = x64_read_gpr(s, f, a, L, v->a, t[0]);
          unsigned sb = x64_read_gpr(s, f, a, L, v->b, t[1]);
          unsigned sc = x64_read_gpr(s, f, a, L, v->c, t[2]);
          x64_push(s, sa);
          x64_push(s, sb);
          x64_push(s, sc);
          x64_pop(s, t[2]);
          x64_pop(s, t[1]);
          x64_pop(s, t[0]);
          x64_blit_key8(s, out, t[0], t[1], t[2], t[3], (uint8_t)(v->imm & 0xffu));
          for (unsigned j = np; j-- > 0;) x64_pop(s, pushed[j]);
          x64_store_result_gpr(s, a, L, i, out);
          break;
        }
        case AIR_BOUNDS_CHECK : {
          if (!f->bc_base || !f->bc_fail_fn) break;
          unsigned addr = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
          int width = v->aux;
          /* off = addr - bc_base; if (off >= bc_span) goto ok; */
          x64_imm(s, L->tmp1, f->bc_base);
          x64_mov(s, L->tmp2, addr);
          x64_rr(s, 0x2b, L->tmp2, L->tmp1); /* tmp2 = off */
          x64_imm(s, L->tmp1, f->bc_span);
          x64_cmp_rr(s, L->tmp2, L->tmp1);
          unsigned jae_ok = x64_jcc_rel32(s, 0x3u);
          /* g = off >> 3; sh_byte = *(int8_t*)(bc_shadow + g) */
          x64_mov(s, L->tmp1, L->tmp2);
          x64_shift_imm(s, 5 /* shr */, L->tmp1, 3);
          x64_push(s, L->tmp2); /* save off */
          x64_imm(s, L->tmp2, f->bc_shadow);
          x64_load_i8_idx(s, L->tmp1, L->tmp2, L->tmp1); /* tmp1 = sh_byte */
          x64_pop(s, L->tmp2); /* restore off */
          x64_alu_imm32(s, 4 /* and */, L->tmp2, 7);
          x64_alu_imm32(s, 0 /* add */, L->tmp2, width);
          x64_cmp_rr(s, L->tmp2, L->tmp1);
          unsigned jle_ok = x64_jcc_rel32(s, 0xeu);
          /* Slow path: call AiwnBoundsFail(addr, width) */
          unsigned fa0 = L->abi.n_int_args > 0
              ? (unsigned)L->abi.int_args[0] : 0u;
          unsigned fa1 = L->abi.n_int_args > 1
              ? (unsigned)L->abi.int_args[1] : 2u;
          x64_mov(s, fa0, addr);
          x64_imm(s, fa1, (uint64_t)width);
          x64_imm(s, L->tmp0, f->bc_fail_fn);
          x64_call_reg(s, L->tmp0);
          unsigned ok_pc = s->len;
          x64_patch_rel32(s, jae_ok, (int32_t)(ok_pc - (jae_ok + 4)));
          x64_patch_rel32(s, jle_ok, (int32_t)(ok_pc - (jle_ok + 4)));
          break;
        }
        case AIR_CALL : {
          const AirCall *c = &f->calls[v->aux];
          /* The intrinsic side effect gives a dead-result call a last use of
         * its own index plus one. Preserve all call/ABI side effects and
         * avoid copying dead results or those read directly at the exit. */
          int scalar_result_used = i != exit_call && (a->last[i] != i+1
              || f->nasms || f->npins);

#if !AIR_X64_WIN64
        if (c->x64_ms_abi) {
            const AirX64AbiProfile *ms = &air_x64_win64_profile;
            if (!x64_ensure(s,96+c->nargs*32))return 0;
            /* Fill stack slots starting at rsp+32 and stage register arguments
             in their home slots. This avoids register move cycles and leaves
             the required 32-byte shadow space with or without stack args. */
            for (unsigned j=0;j<c->nargs;j++) {
              unsigned arg = x64_read_gpr(s,f,a,L,f->call_args[c->arg_start+j].val,L->tmp0);
              x64_store_mem(s,4,(int32_t)j*(int32_t)ms->stack.slot_bytes,arg,8);
            }
            unsigned ms_busy = 0;
            for (unsigned j=0;j<c->nargs&&j<ms->n_arg_gprs;j++)ms_busy |= 1u
                << ms->arg_gprs[j];
            int ms_reg = c->is_short ? -1 : x64_pick_call_reg(L,ms_busy);
            int ms_mem = 0;
            if (!c->is_short) {
              if (ms_reg>=0) {
                unsigned target = x64_read_gpr(s,f,a,L,v->a,(unsigned)ms_reg);
                x64_mov(s,(unsigned)ms_reg,target);
              } else if (x64_reg_at(a,v->a,s->value_pos)<0&&f->v[v->a].op!=AIR_IMM) {
                ms_mem = 1;
              } else {
                if (!L->pinned_mask)return 0;
                unsigned target = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
                x64_store_mem(s,5 /* rbp */,L->call_tmp_disp,target,8);
                ms_mem = 2;
              }
            }
            for (unsigned j=0;j<c->nargs&&j<ms->n_arg_gprs;j++)x64_load_mem(s,ms->arg_gprs[j],4,(int32_t)j*(int32_t)ms->stack.slot_bytes,8,0);
            if (c->is_short) {
              unsigned site = x64_call_rel32(s);
              if (!x64_record_blob_ref(off,site,c->short_data_idx,0,2))return 0;
            } else if (ms_mem) {
              x64_call_mem(s,5 /* rbp */,ms_mem==1?x64_spill_disp(L,x64_spill_at(a,v->a,s->value_pos)):L->call_tmp_disp);
            } else x64_call_reg(s,(unsigned)ms_reg);
            if (c->sysv_ret_abi==AIR_ABI_SSE128)
            x64_movdqu_ldst(s,0,5,L->frame_base_disp+c->sysv_ret_offset,1);
            else x64_store_result_gpr(s,a,L,i,ms->result_gprs[0]);
            break;
          }
#endif
        if (c->x64_tls_gd) {
            if (AIR_X64_WIN64 || !x64_ensure(s,32))return 0;
            /* Contiguous 16-byte ELF sequence. GNU ld can relax it in a PIE
             or executable, while a separately loaded DSO retains TLSGD.
             data16 lea symbol@tlsgd(%rip),%rdi; data16 data16 rex64 call. */
            x64_put(s,UINT32_C(0x3d8d4866),4);
            unsigned arg = s->len;
            x64_put(s,0,4);
            if (!x64_record_blob_ref(off,arg,c->tls_gd_data_idx,0,X64_REF_TLSGD))return 0;
            x64_put(s,UINT32_C(0xe8486666),4);
            unsigned call = s->len;
            x64_put(s,0,4);
            if (!x64_record_blob_ref(off,call,c->short_data_idx,0,2))return 0;
            x64_store_result_gpr(s,a,L,i,0); /* system resolver returns the address in RAX */
            break;
          }
          int is_tail = c->is_sibling_tail && b->exit == AIR_RET
              && i == b->result &&
          !c->is_vararg && !f->is_vararg && !f->has_setjmp &&
          !f->npins && !f->nasms &&
          !c->sysv_ret_abi && !f->sysv_ret_abi &&
          c->ret_f64 == (uint8_t)(f->ret_f64 != 0);
          if (is_tail) {
            for (unsigned t = i + 1; t < b->end; t++)
            if (f->v[t].op != AIR_NOP) {
              is_tail = 0;
              break;
            }
          }
          if (is_tail) {
#if AIR_X64_WIN64
          if (c->nargs > x64_abi.n_arg_gprs) is_tail = 0;
#else
          unsigned ni_t = 0, nf_t = 0;
            for (unsigned j = 0; j < c->nargs; j++) {
              if (f->call_args[c->arg_start + j].on_stack.size) {
                is_tail = 0;
                break;
              }
              if (f->call_args[c->arg_start + j].is_f64) nf_t++;
              else ni_t++;
            }
            if (ni_t > x64_abi.n_arg_gprs || nf_t > x64_abi.n_arg_xmms) is_tail =
                0;
#endif
        }
          /* Legacy SysV callers promise to preserve registers which this
         * foreign convention can destroy; they must regain control. */
          if (c->x64_preserve_none==1)is_tail = 0;
          if (c->x64_preserve_none&&(AIR_X64_WIN64||f->npins||L->classic_pop||c->nargs>6||
           c->is_vararg||c->sysv_ret_abi||c->ret_f64))return 0;
          if (c->musttail && !is_tail) return 0; /* Never silently degrade the guarantee. */
          if (x64_ordinary_call_pack(c,is_tail) && x64_parallel_call_ok(f, L, c)) {
            if (!x64_parallel_call(s, f, a, L, v, c, off)) return 0;
            if (c->sysv_ret_abi)goto deliver_abi_result;
            if (scalar_result_used && !x64_call_result_feeds_ext(f, a, b, i)) {
              if (c->ret_f64) x64_store_result_xmm(s, a, L, i, x64_ret_xmm(L, 0));
              else x64_store_result_gpr(s, a, L, i, x64_ret_gpr(L, 0));
            }
            break;
          }
          if (!x64_ensure(s, 256 + c->nargs * 32)) {
            return 0;
          }
          /* 1. Store stack arguments first (from spill/imm/regs before clobbering arg regs). */
#if AIR_X64_WIN64
        if (is_tail && !c->is_short) {
            unsigned cr = x64_read_gpr(s, f, a, L, v->a, L->tmp1);
            x64_mov(s, L->tmp1, cr);
          }
          for (unsigned j = x64_abi.n_arg_gprs; j < c->nargs; j++) {
            const AirCallArg *ca = &f->call_args[c->arg_start + j];
            int32_t sdisp =
                x64_arg_home_bytes +(int32_t)(j - x64_abi.n_arg_gprs) * x64_stack_slot;
            if (ca->is_f64) {
              unsigned r = x64_read_xmm(s, f, a, L, ca->val, x64_xmm_tmp0);
              x64_movsd_store(s, 4 /* rsp */, sdisp, r);
            } else {
              unsigned r = x64_read_gpr(s, f, a, L, ca->val, L->tmp0);
              x64_store_mem(s, 4 /* rsp */, sdisp, r, 8);
            }
          }
          /* Load register arguments (slots 0..3). Since values crossing calls are spilled
           (or imm/arg), reading them into arg regs cannot clobber any live arg!
           Still, if a value is in a caller-saved reg (last use IS this call), save
           callee-pointer/args carefully by staging any conflicting reg moves?
           Wait: a value whose last use is THIS call might be in a caller-saved reg!
           If we push or stage? Even cleaner: check if any reg arg is in a later target reg! */
          unsigned nreg = c->nargs < L->abi.n_int_args
              ? c->nargs : L->abi.n_int_args;
          if (c->is_vararg && L->abi.mirror_variadic_fp) {
            unsigned j = 0;
            while (j < nreg && !f->call_args[c->arg_start + j].is_f64) ++j;
            if (j < nreg) {
              if (!x64_win64_fp_vararg(s, f, a, L, v, c, nreg, off)) return 0;
              goto deliver_abi_result;
            }
          }
          /* Push GPR reg args that live in caller-saved regs, then pop into target regs! */
          int gpr_pushed[X64_INLINE_GPR_ARGS] = {0};
          for (unsigned j = 0; j < nreg; j++) {
            const AirCallArg *ca = &f->call_args[c->arg_start + j];
            if (!ca->is_f64 && x64_reg_at(a,ca->val,s->value_pos) >= 0) {
              x64_push(s, (unsigned)x64_reg_at(a,ca->val,s->value_pos));
              gpr_pushed[j] = 1;
            }
          }
          for (int j = (int)nreg - 1; j >= 0; j--) {
            if (gpr_pushed[j]) x64_pop(s, (unsigned)L->abi.int_args[j]);
          }
          for (unsigned j = 0; j < nreg; j++) {
            const AirCallArg *ca = &f->call_args[c->arg_start + j];
            if (!ca->is_f64 && !gpr_pushed[j]) {
              unsigned r = x64_read_gpr(s, f, a, L, ca->val, (unsigned)L->abi.int_args[j]);
              x64_mov(s, (unsigned)L->abi.int_args[j], r);
            }
          }
          /* XMM reg args (0..3) */
          for (unsigned j = 0; j < nreg; j++) {
            const AirCallArg *ca = &f->call_args[c->arg_start + j];
            if (ca->is_f64) {
              /* If in another xmm0..3, stage via stack? Win64 has at most 4 */
              unsigned r = x64_read_xmm(s, f, a, L, ca->val, (unsigned)j);
              if (r != j) x64_movapd(s, j, r);
            }
          }
          if (is_tail) {
            x64_emit_epilogue_body(s, f, L);
            if (!c->is_short) {
              x64_jmp_reg(s, L->tmp1);
            } else {
              unsigned site = x64_jmp_rel32(s);
              if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2))
              return 0;
            }
            tail_returned = 1;
            break;
          }
          if (!c->is_short) {
            unsigned win_busy = 0;
            for (unsigned j = 0; j < nreg; j++) {
              if (!f->call_args[c->arg_start + j].is_f64)
              win_busy |= 1u << (unsigned)L->abi.int_args[j];
            }
            if (x64_reg_at(a,v->a,s->value_pos) >= 0 && !(win_busy & (1u << (unsigned)x64_reg_at(a,v->a,s->value_pos)))) {
              x64_call_reg(s, (unsigned)x64_reg_at(a,v->a,s->value_pos));
            } else if (x64_reg_at(a,v->a,s->value_pos) < 0 && f->v[v->a].op != AIR_IMM) {
              x64_call_mem(s, 5 /* rbp */, x64_spill_disp(L,x64_spill_at(a,v->a,s->value_pos)));
            } else {
              int wc = x64_pick_call_reg(L, win_busy);
              if (wc < 0) return 0;
              unsigned cr = x64_read_gpr(s, f, a, L, v->a, (unsigned)wc);
              x64_call_reg(s, cr);
            }
          } else {
            unsigned site = x64_call_rel32(s);
            if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2)) {
              return 0;
            }
          }
#else
        /* SysV x86-64 ABI */
          unsigned gi_c = 0, xi_c = 0, st_c = 0;
          int gpr_arg_idx[AIR_X64_MAX_GPR_ARGS], ngpr_a = 0;
          int xmm_arg_idx[AIR_X64_MAX_XMM_ARGS], nxmm_a = 0, have_full_xmm = 0;
          for (unsigned j = 0; j < c->nargs; j++) {
            const AirCallArg *ca = &f->call_args[c->arg_start + j];
            if (ca->on_stack.size) {
              st_c = air_sysv_arg_slot(st_c,ca->on_stack.align);
              unsigned src = x64_read_gpr(s,f,a,L,ca->val,L->tmp0);
              unsigned scratch = src == L->tmp1 ? L->tmp2 : L->tmp1;
              for (unsigned k=0;k<ca->on_stack.size;) {
                unsigned rem = ca->on_stack.size-k,
                    width = rem >= 8 ? 8 : rem >= 4 ? 4 : rem >= 2 ? 2 : 1;
                if (!x64_ensure(s,32))return 0;
                x64_load_mem(s,scratch,src,(int32_t)k,(int)width,0);
                x64_store_mem(s,4,x64_arg_home_bytes+(int32_t)(st_c*x64_stack_slot+k),scratch,(int)width);
                k += width;
              }
              st_c += (ca->on_stack.size+7) / 8;
            } else if (ca->is_f64) {
              if (xi_c < L->abi.n_fp_args) {
                xmm_arg_idx[nxmm_a++] = (int)j;
                xi_c++;
                int width = (int)air_x64_vec_arg_bytes(ca->is_f64);
                if (width>have_full_xmm)have_full_xmm = width;
              }
              else if (ca->is_f64==AIR_ARG_XMM128) {
                st_c = (st_c+1)&~1u;
                unsigned src = x64_read_gpr(s,f,a,L,ca->val,L->tmp0);
                x64_movdqu_ldst(s,x64_xmm_tmp0,src,0,0);
                x64_movdqu_ldst(s,x64_xmm_tmp0,4,x64_arg_home_bytes+(int32_t)st_c*x64_stack_slot,1);
                st_c += 2;
              }
              else {
                unsigned r = x64_read_xmm(s, f, a, L, ca->val, x64_xmm_tmp0);
                x64_movsd_store(s, 4 /* rsp */, x64_arg_home_bytes + (int32_t)st_c * x64_stack_slot, r);
                st_c++;
              }
            } else {
              if (gi_c < L->abi.n_int_args) {
                gpr_arg_idx[ngpr_a++] = (int)j;
                gi_c++;
              }
              else {
                unsigned r = x64_read_gpr(s, f, a, L, ca->val, L->tmp0);
                x64_store_mem(s, 4 /* rsp */, x64_arg_home_bytes + (int32_t)st_c * x64_stack_slot, r, 8);
                st_c++;
              }
            }
          }
          /* Parallel-safe load of XMM register arguments before GPR args/callee
           staging: x64_read_xmm uses L->tmp0 for float immediates, which may
           overlap argument registers when r10/r11/rax are pinned. */
          /* A full-width XMM source is a GPR-held address. Snapshot it before
           parallel GPR setup can overwrite its address, and snapshot scalar
           XMM sources too so that loading an earlier vector cannot clobber one. */
          int xmm_full_stage = nxmm_a*have_full_xmm;
          if (xmm_full_stage) {
            x64_alu_imm32(s,5,4,xmm_full_stage);
            for (int j=0;j<nxmm_a;j++) {
              if (!x64_ensure(s,32))return 0;
              const AirCallArg *arg =
                  &f->call_args[c->arg_start+(unsigned)xmm_arg_idx[j]];
              if (arg->is_f64==AIR_ARG_ZMM512) {
                unsigned src = x64_read_gpr(s,f,a,L,arg->val,L->tmp0);
                x64_zmm_load(s,x64_xmm_tmp0,src,0);
                x64_zmm_store(s,x64_xmm_tmp0,4,j*have_full_xmm);
              } else if (arg->is_f64==AIR_ARG_YMM256) {
                unsigned src = x64_read_gpr(s,f,a,L,arg->val,L->tmp0);
                x64_ymm_load(s,x64_xmm_tmp0,src,0);
                x64_ymm_store(s,x64_xmm_tmp0,4,j*have_full_xmm);
              } else if (arg->is_f64==AIR_ARG_XMM128) {
                unsigned src = x64_read_gpr(s,f,a,L,arg->val,L->tmp0);
                x64_movdqu_ldst(s,x64_xmm_tmp0,src,0,0);
                x64_movdqu_ldst(s,x64_xmm_tmp0,4,j*have_full_xmm,1);
              } else {
                unsigned src = x64_read_xmm(s,f,a,L,arg->val,x64_xmm_tmp0);
                x64_movsd_store(s,4,j*have_full_xmm,src);
              }
            }
          }
          int xmm_staged = 0;
          for (int j = 0; !xmm_full_stage && j < nxmm_a; j++) {
            unsigned vid =
                f->call_args[c->arg_start +(unsigned)xmm_arg_idx[j]].val;
            if (x64_reg_at(a,vid,s->value_pos) >= 0 && x64_reg_at(a,vid,s->value_pos) != j && x64_reg_at(a,vid,s->value_pos) < nxmm_a) {
              xmm_staged = 1;
              break;
            }
          }
          if (xmm_full_stage) {
            for (int j=0;j<nxmm_a;j++) {
              if (!x64_ensure(s,16))return 0;
              const AirCallArg *arg =
                  &f->call_args[c->arg_start+(unsigned)xmm_arg_idx[j]];
              if (arg->is_f64==AIR_ARG_ZMM512)x64_zmm_load(s,(unsigned)j,4,j*have_full_xmm);
              else if (arg->is_f64==AIR_ARG_YMM256)x64_ymm_load(s,(unsigned)j,4,j*have_full_xmm);
              else if (arg->is_f64==AIR_ARG_XMM128)x64_movdqu_ldst(s,(unsigned)j,4,j*have_full_xmm,0);
              else x64_movsd_load(s,(unsigned)j,4,j*have_full_xmm);
            }
            x64_alu_imm32(s,0,4,xmm_full_stage);
          } else if (xmm_staged) {
            /* Rare cyclic XMM shuffle: spill to temporary stack slots below rsp */
            int sub_x = ((nxmm_a * 8) + 15) &~15;
            x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, sub_x);
            for (int j = 0; j < nxmm_a; j++) {
              unsigned vid =
                  f->call_args[c->arg_start +(unsigned)xmm_arg_idx[j]].val;
              unsigned r = x64_read_xmm(s, f, a, L, vid, x64_xmm_tmp0);
              x64_movsd_store(s, 4 /* rsp */, j * 8, r);
            }
            for (int j = 0; j < nxmm_a; j++)
            x64_movsd_load(s, (unsigned)j, 4 /* rsp */, j * 8);
            x64_alu_imm32(s, 0 /* add */, 4 /* rsp */, sub_x);
          } else {
            for (int j = 0; j < nxmm_a; j++) {
              unsigned vid =
                  f->call_args[c->arg_start +(unsigned)xmm_arg_idx[j]].val;
              unsigned r = x64_read_xmm(s, f, a, L, vid, (unsigned)j);
              x64_movapd(s, (unsigned)j, r);
            }
          }
          int need_rax_setup = x64_sysv_varg_uses_rax(f, c, (unsigned)nxmm_a);
          unsigned busy_mask = need_rax_setup ? (1u << 0) : 0u;
          for (int j = 0; j < ngpr_a; j++)
          busy_mask |= 1u << (unsigned)L->abi.int_args[j];
          /* Stage an indirect callee in a volatile register that is neither pinned
           nor an active argument/RAX register (never L->tmp1 unconditionally, since
           pinning r10/r11 promotes RCX to L->tmp1 and arg 4 overwrites it). Fall
           back to an indirect memory call when all volatile GPRs are busy/pinned. */
          unsigned callee_reg = L->tmp1;
          int use_mem_callee = 0;
          int32_t mem_callee_disp = 0;
          if (!c->is_short) {
            int existing = x64_reg_at(a, v->a, s->value_pos);
            if (!is_tail && existing >= 0 &&
              (unsigned)existing != L->tmp0 && (unsigned)existing != L->tmp2 &&
              !(busy_mask & (1u << (unsigned)existing))) {
              callee_reg = (unsigned)existing;
            } else {
              int cand = x64_pick_call_reg(L, busy_mask);
              if (cand >= 0) {
                callee_reg = (unsigned)cand;
                unsigned cr = x64_read_gpr(s, f, a, L, v->a, callee_reg);
                x64_mov(s, callee_reg, cr);
              } else if (existing >= 0 && !(busy_mask & (1u << (unsigned)existing))) {
                callee_reg = (unsigned)existing;
              } else if (existing < 0 && f->v[v->a].op != AIR_IMM) {
                if (is_tail) return 0;
                use_mem_callee = 1;
                mem_callee_disp = x64_spill_disp(L,x64_spill_at(a,v->a,s->value_pos));
              } else {
                if (is_tail || !L->pinned_mask) return 0;
                unsigned cr = x64_read_gpr(s, f, a, L, v->a, L->tmp0);
                x64_store_mem(s, 5 /* rbp */, L->call_tmp_disp, cr, 8);
                use_mem_callee = 1;
                mem_callee_disp = L->call_tmp_disp;
              }
            }
          }
          /* Stack and XMM arguments are already placed. Use straight
         * register moves for the remaining variadic GPR arguments when
         * the cycle scratch is reserved and cannot be the callee. */
          /* The approved native integer sibling transfer has the same
         * parallel-copy contract as an ordinary call. The indirect target
         * must survive both the cycle scratch and epilogue. Stay on the
         * old path for mixed classes, custom ABIs or rematerialization
         * depending on a register which an earlier copy may overwrite. */
          /* Keep the established encoding for inferred sibling calls. The
         * extended register pack has measured value on ordinary indirect
         * dispatch with every native integer argument register occupied;
         * small direct/partial packs otherwise perturb unrelated text. All
         * explicit musttail edges retain their checked parallel-copy path. */
          int pack_edge = c->musttail
              || (!c->is_short && ngpr_a == (int)L->abi.n_int_args);
          int tail_moves = is_tail && pack_edge && f->is_aot
              && !L->abi.explicit_profile &&
          !L->classic_pop && !nxmm_a && !L->opaque_asm &&
          !f->npins && (c->is_short || callee_reg == L->tmp1) &&
          L->tmp1 != L->tmp2 && x64_parallel_call_ok(f,L,c);
          for (int j=0; tail_moves && j<ngpr_a; ++j) {
            unsigned vid =
                f->call_args[c->arg_start+(unsigned)gpr_arg_idx[j]].val;
            if (x64_reg_at(a,vid,s->value_pos)<0 && f->v[vid].op!=AIR_IMM &&
              x64_spill_at(a,vid,s->value_pos)<0) tail_moves = 0;
          }
          int packed_pn = tail_moves && c->x64_preserve_none == 2
              && f->c_preserve_none;
          if (tail_moves || (c->is_vararg && !f->npins && !L->opaque_asm)) {
            x64_parallel_int_args(s,f,a,L,c,gpr_arg_idx,(unsigned)ngpr_a,
                                packed_pn?x64_pn_args:L->abi.int_args);
          } else {
            /* When no later GPR arg reads a register overwritten by an earlier
           * arg move (always true for 1-arg calls/tail-calls and disjoint packs),
           * emit direct movs instead of stack push/pop pairs. */
            int direct_gpr_ok = !L->classic_pop && ngpr_a > 0;
            unsigned written_mask = 0;
            for (int j = 0; direct_gpr_ok && j < ngpr_a; j++) {
              unsigned vid =
                  f->call_args[c->arg_start +(unsigned)gpr_arg_idx[j]].val;
              int sr = x64_reg_at(a, vid, s->value_pos);
              if (sr >= 0) {
                if (written_mask & (1u << (unsigned)sr)) direct_gpr_ok = 0;
              } else if (f->v[vid].op != AIR_IMM && x64_spill_at(a, vid, s->value_pos) < 0) {
                direct_gpr_ok = 0;
              }
              written_mask |= 1u << (unsigned)L->abi.int_args[j];
            }
            if (direct_gpr_ok) {
              for (int j = 0; j < ngpr_a; j++) {
                unsigned vid =
                    f->call_args[c->arg_start +(unsigned)gpr_arg_idx[j]].val;
                unsigned dst = (unsigned)L->abi.int_args[j];
                unsigned r = x64_read_gpr(s, f, a, L, vid, dst);
                x64_mov(s, dst, r);
              }
            } else {
              int gpr_pushed[X64_INLINE_GPR_ARGS] = {0};
              for (int j = 0; j < ngpr_a; j++) {
                unsigned vid =
                    f->call_args[c->arg_start +(unsigned)gpr_arg_idx[j]].val;
                if (x64_reg_at(a,vid,s->value_pos) >= 0) {
                  x64_push(s, (unsigned)x64_reg_at(a,vid,s->value_pos));
                  gpr_pushed[j] = 1;
                }
              }
              for (int j = ngpr_a - 1; j >= 0; j--) {
                if (gpr_pushed[j]) x64_pop(s, (unsigned)L->abi.int_args[j]);
              }
              for (int j = 0; j < ngpr_a; j++) {
                if (!gpr_pushed[j]) {
                  unsigned vid =
                      f->call_args[c->arg_start +(unsigned)gpr_arg_idx[j]].val;
                  unsigned r = x64_read_gpr(s, f, a, L, vid, (unsigned)L->abi.int_args[j]);
                  x64_mov(s, (unsigned)L->abi.int_args[j], r);
                }
              }
            }
          }
          /* SysV vararg metadata: %al = number of XMM arg regs. The native
           convention also mirrors the guest argc into %ah; a profile may
           select another GPR or none. */
          if (need_rax_setup) {
            int8_t argc_reg = AIR_ABI_REG_AH; /* native default */
            const AirAbiProfile *ap = f->abi_profile;
            if (!ap && air_abi_profile_depth()) ap = air_abi_current_profile();
            if (ap) argc_reg = ap->argc_reg;
            int argc_gpr = -1;
            if (argc_reg >= 0 && argc_reg < 16 && argc_reg != 0) {
              argc_gpr = argc_reg;
              for (unsigned j = 0; j < (unsigned)ngpr_a; j++)
              if (L->abi.int_args[j] == argc_gpr) argc_gpr = -1;
              if (argc_gpr == (int)callee_reg || argc_gpr == (int)L->tmp0 ||
                argc_gpr == (int)L->tmp1 || argc_gpr == (int)L->tmp2 ||
                x64_abi_saved_gpr(L, argc_gpr))
              argc_gpr = -1;
              for (unsigned j = 0; j < L->abi.n_ret_gprs; j++)
              if (L->abi.ret_gprs[j] == argc_gpr) argc_gpr = -1;
            }
            if (argc_reg == AIR_ABI_REG_AH) {
              if (c->has_vargc_val) {
                unsigned vr = x64_read_gpr(s, f, a, L, c->vargc_val, 0 /* rax */);
                x64_mov(s, 0 /* rax */, vr);
                x64_alu_imm32(s, 4 /* and */, 0, 0xff);
                x64_shift_imm(s, 4 /* shl */, 0, 8);
                if (nxmm_a > 0) x64_alu_imm32(s, 1 /* or */, 0, nxmm_a);
              } else {
                uint64_t ax = ((uint64_t)(c->vargc_imm & 0xff) << 8)
                    | (uint64_t)(nxmm_a & 0xff);
                x64_imm(s, 0 /* rax */, ax);
              }
            } else {
              /* No %ah mirror: %al still carries the XMM count. An argc GPR is
             * materialized only when it cannot collide with an argument,
             * staging, scratch, callee-saved or result register. */
              if (argc_gpr >= 0) {
                if (c->has_vargc_val) {
                  unsigned vr = x64_read_gpr(s, f, a, L, c->vargc_val, (unsigned)argc_gpr);
                  if (vr != (unsigned)argc_gpr) x64_mov(s, (unsigned)argc_gpr, vr);
                  x64_alu_imm32(s, 4 /* and */, (unsigned)argc_gpr, 0xff);
                } else {
                  x64_imm(s, (unsigned)argc_gpr, (uint64_t)(c->vargc_imm & 0xff));
                }
              }
              x64_imm(s, 0 /* rax */, (uint64_t)(nxmm_a & 0xff));
            }
          }
          if (c->x64_preserve_none) {
            if (!c->is_short&&(use_mem_callee||(callee_reg!=11&&callee_reg!=10&&callee_reg!=0)))return 0;
            if (is_tail)x64_emit_epilogue_body(s,f,L);
            else {
              /* Even number of pushes: preserve 16-byte call alignment; rbp
             * and the five SysV nonvolatile GPRs survive a foreign call. */
              static const unsigned saved[6] = {3, 5, 12, 13, 14, 15};
              for (unsigned j=0;j<6;++j)x64_push(s,saved[j]);
            }
            if (!packed_pn)for (unsigned j=0;j<c->nargs;++j)
            x64_mov(s,(unsigned)x64_pn_args[j],(unsigned)L->abi.int_args[j]);
          }
          if (is_tail) {
            if (!c->x64_preserve_none)x64_emit_epilogue_body(s, f, L);
            if (!c->is_short) {
              x64_jmp_reg(s, callee_reg);
            } else {
              unsigned site = x64_jmp_rel32(s);
              if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2))
              return 0;
            }
            tail_returned = 1;
            break;
          }
          if (!c->is_short) {
            if (use_mem_callee) x64_call_mem(s, 5 /* rbp */, mem_callee_disp);
            else x64_call_reg(s, callee_reg);
          } else {
            unsigned site = x64_call_rel32(s);
            if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2)) {
              return 0;
            }
          }
          if (c->x64_preserve_none) {
            static const unsigned restore[6] = {15, 14, 13, 12, 5, 3};
            for (unsigned j=0;j<6;++j)x64_pop(s,restore[j]);
          }
#endif
        deliver_abi_result :;
          /* Preserve ordinary call semantics. A positive producer witness
         * alone is insufficient: recheck the final IR, identity and ABI
         * after optimization. No call reload/edge bridge may clobber the
         * live physical result lanes before the ordinary epilogue. */
          const AirValue *rh = b->exit == AIR_RET ? f->v+b->result : NULL;
          const X64RaBinding *rb = L->holes ? L->holes->residency : NULL;
          if (!AIR_X64_WIN64&&air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)&&
           c->x64_private_return&&i+1==b->end&&rh&&
           rh->op==AIR_FRAME_ADDR&&(int64_t)rh->imm==c->sysv_ret_offset&&
           c->sysv_ret_abi==f->sysv_ret_abi&&!air_x87_result_slots(c->sysv_ret_abi)&&
           c->sysv_ret_abi<16&&(c->sysv_ret_abi>>2)&&
           !L->graph_splits&&(!rb||!rb->index||!rb->index[k])&&!f->abi_profile&&
           !f->nasms&&!f->npins&&!f->has_setjmp&&!f->x64_gnu_setjmp&&
           !c->x64_preserve_none&&!f->x64_debug&&!f->x64_cfi) {
            abi_return_live = 1;
            break;
          }
          unsigned x87_count = air_x87_result_slots(c->sysv_ret_abi);
          if (x87_count) {
            /* Spill real ST0, then imaginary ST1 for COMPLEX_X87. */
            int32_t d = L->frame_base_disp+c->sysv_ret_offset;
            for (unsigned j=0;j<x87_count;j++)x64_x87_mem(s,5,d+(int32_t)j*16,1);
          } else if (c->sysv_ret_abi==AIR_ABI_ZMM512) {
            x64_zmm_store(s,air_x64_sysv_profile.result_xmms[0],5,L->frame_base_disp+c->sysv_ret_offset);
          } else if (c->sysv_ret_abi==AIR_ABI_AVX256) {
            x64_ymm_store(s,air_x64_sysv_profile.result_xmms[0],5,L->frame_base_disp+c->sysv_ret_offset);
          } else if (c->sysv_ret_abi==AIR_ABI_SSE128) {
            x64_movdqu_ldst(s,air_x64_sysv_profile.result_xmms[0],5,
                          L->frame_base_disp+c->sysv_ret_offset,1);
          } else if (c->sysv_ret_abi) {
            int32_t d = L->frame_base_disp+c->sysv_ret_offset;
            unsigned gi = 0, xi = 0, abi = c->sysv_ret_abi;
            /* AIR's sysv_ret_abi encoding explicitly names SysV result lanes. */
            for (unsigned j=0;j<2;j++,abi>>=2) {
              unsigned c1 = abi&3;
              if (c1==AIR_ABI_INTEGER)
              x64_store_mem(s,5,d+(int32_t)j*8,x64_ret_gpr(L,gi++),8);
              else if (c1==AIR_ABI_SSE)
              x64_movsd_store(s,5,d+(int32_t)j*8,x64_ret_xmm(L,xi++));
            }
          } else if (scalar_result_used && !x64_call_result_feeds_ext(f, a, b, i)) {
            if (c->ret_f64) {
              x64_store_result_xmm(s, a, L, i, x64_ret_xmm(L, 0));
            } else {
              unsigned vset_r = 0;
              unsigned retarget_vs = x64_vset_retarget_home(s, f, a, L, b, i, flags_copy, sc->var_zext, sc->var_sext, &vset_r);
              if (retarget_vs != UINT32_MAX) {
                x64_mov(s, vset_r, x64_ret_gpr(L, 0));
                skip_vset_id = retarget_vs;
              } else {
                x64_store_result_gpr(s, a, L, i, x64_ret_gpr(L, 0));
              }
            }
          }
          break;
        }
        case AIR_PREFETCH : {
          /* Baseline x86-64 uses the same SSE cache hint for reads and writes.
         * Encoding: 0F 18 /0..3 (NTA, T0, T1, T2), no architectural load. */
          static const unsigned hint[4] = {0, 3, 2, 1};
          unsigned tag = hint[v->aux&3];
          const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
          if (ap && !ap->is_lea) {
            int32_t disp = ap->disp;
            unsigned base;
            if (ap->base == X64_ADDR_FRAME_BASE) {
              int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
              if (fd < INT32_MIN || fd > INT32_MAX) return 0;
              base = 5;
              disp = (int32_t)fd;
            } else {
              base = x64_read_gpr(s, f, a, L, ap->base, L->tmp1);
            }
            if (ap->index == X64_ADDR_NONE) {
              x64_put_rex_opt(s, 0, tag, 0, base);
              x64_put(s, 0x180fu, 2);
              x64_mem_disp(s, tag, base, disp);
            } else {
              unsigned idx = (ap->index == ap->base) ? base
              : x64_read_gpr(s, f, a, L, ap->index, L->tmp2);
              x64_put_rex_opt(s, 0, tag, idx, base);
              x64_put(s, 0x180fu, 2);
              x64_mem_scaled_disp(s, tag, base, idx, ap->scale, disp);
            }
            break;
          }
          unsigned addr = x64_read_gpr(s,f,a,L,v->a,L->tmp0);
          x64_put_rex_opt(s,0,tag,0,addr);
          x64_put(s,0x180fu,2);
          x64_mem_disp(s,tag,addr,0);
          break;
        }
        case AIR_X64_PAUSE :
        x64_pause(s);
        break;
        case AIR_RAW_ASM : {
          AirRawAsm *ra = &f->asms[v->aux];
          if (air_x64_elf_label(ra)) {
            if (AIR_X64_WIN64) return 0;
            ra->emit_off = s->len;
            break;
          }
          if (ra->x64_fragment) {
            if (ra->bytes||ra->len||ra->reloc_start||ra->nrelocs||
             !x64_emit_native_fragment(s,f,L,(AirX64Fragment)ra->x64_fragment))return 0;
            break;
          }
          if (f->x64_place_raw)
          f->x64_place_raw(f->x64_place_raw_context,(unsigned)v->aux,s->len,ra);
          if (!x64_ensure(s, ra->len + 16)) {
            return 0;
          }
          ra->emit_off = s->len;
          if (ra->len) {
            memcpy(s->bytes + s->len, ra->bytes, ra->len);
            s->len += ra->len;
            sc->rbp_cache.end = UINT_MAX;
          }
          break;
        }
        default :
        s->unsupported = 1;
        s->rejected_line = (unsigned)v->line;
        return 0;
      }
      if (L->redir_val != UINT32_MAX && L->redir_val != i)
      L->redir_val = UINT32_MAX;
      if (fn_has_ymm && x64_op_uses_ymm(f, v)) {
        if (f->nb > 4096) x64_vzeroupper(s);
        else ymm_dirty = 1;
      }
      if (L->graph_splits && v->op==AIR_CALL && !x64_graph_call_bridge(s,f,a,L,b,i,1)) return 0;
      if (f->x64_debug&&v->debug_location&&s->len>debug_start)
      x64_debug_emit(f,L,debug_start,v->debug_location);
    }

    /* ---- Block Terminator ---- */
    if (!x64_ensure(s, 128)) {
      return 0;
    }
    s->value_pos = b->end; /* the exit consumes b->result at the block end */
    L->redir_val = UINT32_MAX;
    /* Native-private unconditional edge assignments precede the terminator
     * boundary, so all physical branch/switch fixups see their bytes. */
    unsigned edge_begin = s->len;
    if (!x64_edge_emit(s, L, k)) return 0;
    if (exit_call != UINT32_MAX) {
      L->redir_val = exit_call;
      L->redir_reg = x64_ret_gpr(L, 0);
    }
    if (!x64_edge_preserves_flags(L, k)) zf_val = -1;
    if (s->len != edge_begin || !x64_edge_preserves_flags(L, k)) cmp_val = -1;
    off->end[k] = s->len;
    prev_fell_through = 0;
    if (b->exit == AIR_RET) {
      if (!tail_returned) {
        if (fn_has_ymm && (ymm_dirty || fn_has_v256_var || s->use_vex_sse)) {
          x64_vzeroupper(s);
          ymm_dirty = 0;
        }
        unsigned ret_g = x64_ret_gpr(L, 0), ret_x = x64_ret_xmm(L, 0);
        unsigned x87_count = air_x87_result_slots(f->sysv_ret_abi);
        if (abi_return_live) { /* Same physical lanes as the incoming call result. */
        } else if (x87_count) {
          unsigned src = x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          /* Load imaginary first so the real component is on top at ret. */
          while (x87_count)x64_x87_mem(s,src,(int32_t)(--x87_count)*16,0);
        } else if (f->sysv_ret_abi==AIR_ABI_ZMM512) {
          unsigned src = x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          x64_zmm_load(s,ret_x,src,0);
        } else if (f->sysv_ret_abi==AIR_ABI_AVX256) {
          unsigned src = x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          x64_ymm_load(s,ret_x,src,0);
        } else if (f->sysv_ret_abi==AIR_ABI_SSE128) {
          unsigned src = x64_read_gpr(s,f,a,L,b->result,L->tmp0);
          x64_movdqu_ldst(s,ret_x,src,0,0);
        } else if (L->pair_return) {
          /* Read immutable block-entry homes, not transient VGET copies.
           * RAX is reserved scratch, so writing it first cannot destroy
           * either home, even when the first source is RDX. */
          unsigned lane = 0;
          for (unsigned i = b->start; i < b->end; i++) if (f->v[i].op == AIR_STORE) {
            unsigned dst = x64_ret_gpr(L, lane++);
            const AirValue *x = f->v + f->v[i].b;
            if (x->op == AIR_IMM) x64_imm(s, dst, x->imm);
            else if (a->var_reg[x->imm] >= 0) x64_mov(s, dst, (unsigned)a->var_reg[x->imm]);
            else x64_load_mem(s, dst, 5, x64_var_disp(L, a->var_slot[x->imm]), 8, 0);
          }
        } else if (f->sysv_ret_abi) {
          unsigned base = L->tmp0;
          unsigned r0 = x64_ret_gpr(L,0), r1 = x64_ret_gpr(L,1);
          if (base==r0||base==r1)base = L->tmp1;
          if (base==r0||base==r1)base = L->tmp2;
          unsigned src = x64_read_gpr(s,f,a,L,b->result,base);
          x64_mov(s,base,src);
          src = base;
          unsigned gi = 0, xi = 0, abi = f->sysv_ret_abi;
          for (unsigned j=0;j<2;j++,abi>>=2) {
            unsigned c1 = abi&3;
            if (c1==AIR_ABI_INTEGER)
            x64_load_mem(s,x64_ret_gpr(L,gi++),src,(int32_t)j*8,8,0);
            else if (c1==AIR_ABI_SSE)
            x64_movsd_load(s,x64_ret_xmm(L,xi++),src,(int32_t)j*8);
          }
        } else if (f->ret_f64) {
          if (air_is_xmm_type(f->v[b->result].type)) {
            unsigned xr = x64_read_xmm(s, f, a, L, b->result, ret_x);
            x64_movapd(s, ret_x, xr);
            x64_movq_f2i(s, ret_g, ret_x, f->use_avx);
          } else {
            unsigned gr = x64_read_gpr(s, f, a, L, b->result, ret_g);
            x64_mov(s, ret_g, gr);
            x64_movq_i2f(s, ret_x, ret_g, f->use_avx);
          }
        } else if (x64_spill_at(a, b->result, s->value_pos) == X64_RET_RAX) {
          /* Terminal integer result was computed directly into ret_g (RAX).
           * Ensure 32-bit returns satisfy the widened 64-bit RAX ABI contract. */
          AirType rt = f->v[b->result].type;
          if (rt == AIR_I32 && !x64_val_already_sext(f, b->result, 4))
          x64_sext(s, ret_g, ret_g, 4);
          else if (rt == AIR_U32 && !x64_val_already_zext(f, b->result, 4))
          x64_zero_extend32(s, ret_g);
        } else if (!(L->void_return && f->v[b->result].op==AIR_IMM &&
                     f->v[b->result].type==AIR_U64 && !f->v[b->result].imm &&
                     f->v[b->result].symbol_kind==AIR_SYMBOL_NONE)) {
          const AirValue *rv = &f->v[b->result];
          /* Terminal PRE can return the exact literal just materialized for
           * a preceding store. The existing per-block scratch witness proves
           * that no machine byte has intervened and the store did not clobber
           * its source. A native residency home other than tmp0, 32-bit
           * normalization, symbolic values and raw labels are not admitted. */
          int reuse_store = store_literal.return_proven && store_literal.end == s->len &&
              rv->op == AIR_IMM && air_int_width(rv->type) == 64u &&
              rv->symbol_kind == AIR_SYMBOL_NONE && rv->imm == store_literal.bits;
          if (reuse_store) {
            const char *trial = getenv("AIR_SSA_SPL_MEM_PRE_TRIAL");
            reuse_store = trial && !strcmp(trial, "1");
          }
          unsigned gr = reuse_store ? L->tmp0 : x64_read_gpr(s, f, a, L, b->result, ret_g);
          AirType rt = rv->type;
          if (rt == AIR_I32 && !x64_val_already_sext(f, b->result, 4))
          x64_sext(s, ret_g, gr, 4);
          else if (rt == AIR_U32 && !x64_val_already_zext(f, b->result, 4))
          x64_zext(s, ret_g, gr, 4);
          else
          x64_mov(s, ret_g, gr);
        }
        if (sw_active && sw_prefix[k]) {
          x64_ret(s);
        } else {
          int share = (f->x64_opt_flags & AIR_X64_OPT_SHARED_EPILOGUE) &&
          !L->leaf_noframe && shared_epilogue != UINT32_MAX &&
          shared_epilogue_bytes > 5 && x64_cold_return(f, k);
          if (share) {
            unsigned site = x64_jmp_rel32(s);
            x64_patch_rel32(s, site, (int32_t)(shared_epilogue - (site + 4)));
            if (pgo_nfix < f->nb * 2u)
            pgo_fix[pgo_nfix++] = (X64PgoFixup){site, f->nb};
            else
            shared_fixup_overflow = 1;
          } else {
            unsigned start = s->len;
            x64_emit_epilogue(s, f, L);
            if ((f->x64_opt_flags & AIR_X64_OPT_SHARED_EPILOGUE) &&
                !L->leaf_noframe && shared_epilogue == UINT32_MAX) {
              shared_epilogue = start;
              shared_epilogue_bytes = s->len - start;
            }
          }
        }
      }
    } else if (b->exit == AIR_JMP) {
      int can_thread = (f->is_aot || (pgo_order && f->heavy_opt)) &&
      (!f->nasms || closed_labels_ok) &&
      (!f->x64_debug || (L->holes && L->holes->residency));
      unsigned jt = x64_follow_empty_jmp(f, a, L, can_thread, b->target);
      unsigned nt = next_k < f->nb ? x64_follow_empty_jmp(f, a, L, can_thread, next_k) : next_k;
      if (jt != next_k && (!can_thread || jt != nt)) {
        unsigned site = x64_jmp_rel32(s);
        if (pgo_nfix < f->nb * 2u)
        pgo_fix[pgo_nfix++] = (X64PgoFixup){site, jt};
        if (pgo_order && f->x64_opt_stats&&!source_order) f->x64_opt_stats->pgo_extra_jmps++;
        prev_fell_through = 0;
      } else {
        prev_fell_through = 1;
      }
    } else if (b->exit == AIR_JNZ) {
      /* Always invert when the taken target is physically next (eliminating
       * `jcc +skip; jmp` double-branches) and thread empty forwarder JMPs. */
      int can_thread = (f->is_aot || (pgo_order && f->heavy_opt)) &&
      (!f->nasms || closed_labels_ok) &&
      (!f->x64_debug || (L->holes && L->holes->residency));
      unsigned orig_ft = air_jnz_false(b, k);
      unsigned true_t = x64_follow_empty_jmp(f, a, L, can_thread, b->target);
      unsigned false_t = (orig_ft < f->nb)
          ? x64_follow_empty_jmp(f, a, L, can_thread, orig_ft)
      : orig_ft;
      unsigned next_t = next_k < f->nb ? x64_follow_empty_jmp(f, a, L, can_thread, next_k) : next_k;
      int invert = true_t != false_t &&
      (next_k == true_t || (can_thread && next_t == true_t));
      unsigned site;
      if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
        X64MemOpnd mmo;
        if (x64_try_fold_mem_masked(f, a, L, b, k, &mmo)) {
          int packed[7] = {
            (int)mmo.base_reg, mmo.index_reg, (int)mmo.scale, (int)mmo.disp,
            mmo.width, (int)(uint32_t)mmo.imm, (int)(uint32_t)(mmo.imm >> 32)
          };
          x64_emit_masked_branch(s, f, a, L, b, invert, packed);
        } else {
          x64_emit_masked_branch(s, f, a, L, b, invert, NULL);
        }
        site = s->len - 4;
      } else if (fp_branch_cc) {
        site = x64_jcc_rel32(s, fp_branch_cc ^ (unsigned)invert);
      } else if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO) {
        const AirValue *cv = &f->v[b->result];
        X64MemOpnd mo;
        if (x64_try_fold_mem_zero(f, a, L, b, k, cv->a, (unsigned)fused_cmp, &mo)) {
          x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp, mo.width, 0);
        } else if ((int)cv->a != zf_val) {
          int cr = -1, csp = -1;
          int cwide = air_int_width(f->v[cv->a].type) != 32;
          x64_selected_home(s, a, L, cv->a, 0, &cr, &csp);
          if (!L->leaf_noframe && cr < 0 && csp >= 0 && f->v[cv->a].op != AIR_IMM) {
            x64_cmp_mem_imm(s, 5, -1, 0, x64_spill_disp(L, csp), cwide ? 8 : 4, 0);
          } else {
            unsigned cond = x64_read_gpr(s, f, a, L, cv->a, L->tmp0);
            x64_test_rr_width(s, cond, cond, cwide);
          }
        }
        site = x64_jcc_rel32(s, invert ? 0x5u /* jne */ : 0x4u /* je */);
      } else if (fused_cmp >= 0 || flags_copy >= 0) {
        const AirValue *cv = &f->v[b->result];
        AirCc eff_cc = (AirCc)cv->aux;
        unsigned x86_cc = 0;
        int has_x86_cc = 0;
        if (flags_copy < 0 && !(a->spill[b->result] == AIR_CMP_SELECT_FUSED && cmp_val == (int)b->result)) {
          X64MemOpnd mo;
          if (fused_cmp >= 0 && a->spill[b->result]!=AIR_CMP_SELECT_FUSED &&
              x64_try_fold_mem_alu_ex(f, a, L, b, k, (unsigned)fused_cmp, fused_cmp,
                                      sc->var_zext, sc->var_sext, &mo)) {
            if (mo.is_imm) {
              x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp,
                              mo.width, mo.imm);
            } else if (mo.is_rip) {
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
              unsigned site = x64_cmp_rip_reg(s, mo.width, mo.mem_lhs, lhs);
              if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
              return 0;
            } else {
              unsigned lhs = x64_read_gpr(s, f, a, L, mo.other_id, L->tmp0);
              x64_cmp_mem_reg(s, mo.width, mo.mem_lhs, lhs,
                              mo.base_reg, mo.index_reg, mo.scale, mo.disp);
            }
            if (mo.cc_override) eff_cc = (AirCc)(mo.cc_override - 1u);
          } else if (x64_cmp_matches_flags(f, cv, zf_val, &x86_cc)) {
            has_x86_cc = 1;
          } else {
            int narrowed = 0;
            eff_cc = x64_cmp_value_ex(s, f, a, L, sc->var_zext, cv, &narrowed);
          }
        }
        unsigned cc = (flags_copy >= 0 && flags_copy_cc)
            ? (flags_copy_cc - 1u)
        : (has_x86_cc ? x86_cc : x64_cc_from_air(eff_cc));
        site = x64_jcc_rel32(s, invert ? (cc ^ 1u) : cc);
      } else {
        X64MemOpnd mo;
        if (x64_try_fold_mem_zero(f, a, L, b, k, b->result, b->end, &mo)) {
          x64_cmp_mem_imm(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp, mo.width, 0);
        } else if ((int)b->result != zf_val) {
          int cr = -1, csp = -1;
          int cwide = air_int_width(f->v[b->result].type) != 32;
          x64_selected_home(s, a, L, b->result, 0, &cr, &csp);
          if (!L->leaf_noframe && cr < 0 && csp >= 0 && f->v[b->result].op != AIR_IMM) {
            x64_cmp_mem_imm(s, 5, -1, 0, x64_spill_disp(L, csp), cwide ? 8 : 4, 0);
          } else {
            unsigned cond = x64_read_gpr(s, f, a, L, b->result, L->tmp0);
            x64_test_rr_width(s, cond, cond, cwide);
          }
        }
        site = x64_jcc_rel32(s, invert ? 0x4u /* je */ : 0x5u /* jne */);
      }
      if (pgo_nfix < f->nb * 2u)
      pgo_fix[pgo_nfix++] = (X64PgoFixup){site, invert ? false_t : true_t};
      if (invert) {
        if (pgo_order && f->x64_opt_stats) {
          if (source_order) f->x64_opt_stats->source_inverted++;
          else f->x64_opt_stats->pgo_branch_inverted++;
        }
        prev_fell_through = 1;
      } else if (next_k != false_t && (!can_thread || next_t != false_t)) {
        /* Keep the not-taken edge correct when the false target is not the
         * physically next block. */
        unsigned js = x64_jmp_rel32(s);
        if (pgo_nfix < f->nb * 2u)
        pgo_fix[pgo_nfix++] = (X64PgoFixup){js, false_t};
        if (pgo_order && f->x64_opt_stats && !source_order)
        f->x64_opt_stats->pgo_extra_jmps++;
        prev_fell_through = 0;
      } else {
        prev_fell_through = 1;
      }
    } else if (b->exit == AIR_NEXT) {
      prev_fell_through = 1;
      if (pgo_order || sc->reach) {
        int can_thread = (f->is_aot || f->heavy_opt) &&
        (!f->nasms || closed_labels_ok) &&
        (!f->x64_debug || (L->holes && L->holes->residency));
        unsigned nt = (k + 1 < f->nb)
            ? x64_follow_empty_jmp(f, a, L, can_thread, k + 1)
        : k + 1;
        unsigned nxt = next_k < f->nb ? x64_follow_empty_jmp(f, a, L, can_thread, next_k) : next_k;
        if (next_k != nt && (!can_thread || nxt != nt)) {
          unsigned site = x64_jmp_rel32(s);
          if (pgo_nfix < f->nb * 2u)
          pgo_fix[pgo_nfix++] = (X64PgoFixup){site, nt};
          if (pgo_order && f->x64_opt_stats&&!source_order) f->x64_opt_stats->pgo_extra_jmps++;
          prev_fell_through = 0;
        }
      }
    } else if (b->exit == AIR_SWITCH) {
      /* Reordered switches never use an implicit fallthrough. This also
       * makes padding of a physical successor unexecuted by the switch.
       * Save the exact terminator end, not the next block's padded start. */
      unsigned sw_next = sw_end_arr ? UINT32_MAX : next_k;
      if (!x64_emit_switch(s, f, b, a, L, sw_next, NULL)) return 0;
      if (sw_end_arr)sw_end_arr[k] = s->len;
      prev_fell_through = 0;
    } else if (b->exit == AIR_JMPI) {
      X64MemOpnd mo;
      if (x64_try_fold_mem_jmpi(f, a, L, b, k, &mo)) {
        if (mo.is_rip) {
          unsigned site = x64_jmp_rip(s);
          if (!x64_record_blob_ref(off, site, mo.rip_data_idx, mo.rip_extra, 0))
          return 0;
        } else {
          x64_jmp_mem_scaled(s, mo.base_reg, mo.index_reg, mo.scale, mo.disp);
        }
      } else {
        unsigned tgt = x64_read_gpr(s, f, a, L, b->result, L->tmp0);
        x64_jmp_reg(s, tgt);
      }
      prev_fell_through = 0;
    } else if (b->exit == AIR_TRAP) {
      x64_ud2(s);
      prev_fell_through = 0;
    } else {
      prev_fell_through = 0;
    }
  }

  /* ---- Fixups ---- */
  const X64RaBinding *placed = L->holes ? L->holes->residency : NULL;
  int relax = (placed
               || f->is_aot) && !keep_value_offsets && !icache_pad_spent
      && !shared_fixup_overflow;
  for (unsigned i = 0; i < pgo_nfix; i++) {
    unsigned tgt = pgo_fix[i].target;
    if (tgt == f->nb) continue; /* shared epilogue already patched */
    if (!x64_fixup(s, pgo_fix[i].site, off->block[tgt])) return 0;
  }
  {
    int final_ok = !relax ||
    x64ra_finalize_branches_full(f, off, s, &fp_pool, pgo_fix, pgo_nfix,
                                                placed ? placed->trace : 0, L->meta,
                                                sw_end_arr, shared_epilogue);
    if (!final_ok) return 0;
  }
  /* Only switch terminators are re-emitted after all target offsets are known.
   * Position-independent table entries need no host/linker relocations. */
  if (f->nswitches) {
    unsigned total = s->len;
    for (unsigned pos = 0; pos < f->nb; pos++) {
      unsigned k = pgo_order ? pgo_order[pos] : pos;
      if (sc->reach && !sc->reach[k]) continue;
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_SWITCH) continue;
      unsigned next_k = UINT32_MAX;
      for (unsigned npos = pos + 1; npos < f->nb; npos++) {
        unsigned cand = pgo_order ? pgo_order[npos] : npos;
        if (!sc->reach || sc->reach[cand]) {
          next_k = cand;
          break;
        }
      }
      s->len = off->end[k];
      s->value_pos = b->end;
      unsigned sw_next = sw_end_arr ? UINT32_MAX : next_k;
      unsigned sw_end = sw_end_arr ? sw_end_arr[k] :
      (next_k < f->nb ? off->block[next_k] : total);
      if (!x64_emit_switch(s, f, b, a, L, sw_next, off->block) ||
          s->len != sw_end) return 0;
    }
    s->len = total;
  }
  for (unsigned i = 0; i < off->nladdr_refs; i++) {
    unsigned site = off->laddr_refs[i].site;
    unsigned tb = off->laddr_refs[i].target_block;
    int64_t disp = (int64_t)off->block[tb] -(int64_t)(site + 4);
    if (disp < INT32_MIN || disp > INT32_MAX ||
        !x64_patch_rel32(s, site, (int32_t)disp)) {
      return 0;
    }
  }
  return !s->failed && s->len > 0 && x64_fp_pool_finish(s, &fp_pool);
}
