static int no_fp_abi(const AirFunction *f, unsigned abi, int floating) {
  if (f->x64_no_x87 && air_x87_result_slots(abi))return 0;
  if (f->x64_no_sse && (floating || air_x64_vec_abi_bytes(abi) || (!air_x87_result_slots(abi) &&
      ((abi&3)==AIR_ABI_SSE || (abi>>2)==AIR_ABI_SSE))))return 0;
  return 1;
}
static int x64_op_requires_sse(AirOp op) {
  switch (op) {
    case AIR_V128_BIN_MEM :
    case AIR_V128_LANE_MEM :
    case AIR_V128_FMA_ACCUM_MEM :
    case AIR_V256_LANE_MEM :
    case AIR_X64_V256_CMP :
    case AIR_X64_V256_MOVEMASK :
    case AIR_V128_LOAD :
    case AIR_V128_STORE :
    case AIR_V128_BIN_RR :
    case AIR_V128_LANE_RR :
    case AIR_V128_SPLAT_RR :
    case AIR_V256_FMADD_RR :
    case AIR_VEC_CMP_MASK :
    return 1;
    default :
    return op >= AIR_X64_V128_CMP && op <= AIR_X64_V128_MOVNTDQ;
  }
}

static int x64_validate_fn(const AirFunction *f, AirCompileError *error) {
  if (f->x64_gnu_setjmp&&(AIR_X64_WIN64||!f->has_setjmp||f->x64_realign_rsp))
  return air_compile_fail(error,"GNU setjmp requires the standard x86-64 SysV stack layout",0);
  if (f->skip_verify) for (unsigned i=0; i<f->nv; ++i) {
    const AirValue *v = &f->v[i];
    if (!air_native_mem_mode_valid(f,i))
    return air_compile_fail(error,"invalid AIR memory mode",(unsigned)v->line);
  }
  if (f->x64_no_sse || f->x64_no_x87) {
    if (!no_fp_abi(f,f->sysv_ret_abi,f->ret_f64))
    return air_compile_fail(error,"return value requires a disabled floating-point register",0);
    for (unsigned p=0;f->x64_no_sse && p<f->argc;p++)
    if (f->param_f64[p])return air_compile_fail(error,"parameter requires a disabled SSE register",0);
    for (unsigned i=0;i<f->nv;i++) {
      const AirValue *v = &f->v[i];
      if (f->x64_no_sse && (air_is_float_type(v->type) || v->type==AIR_SVEC ||
          x64_op_requires_sse(v->op)))
      return air_compile_fail(error,"SSE instruction required but disabled",v->line);
      if (v->op==AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        if (!no_fp_abi(f,c->sysv_ret_abi,c->ret_f64))
        return air_compile_fail(error,"call result requires a disabled floating-point register",v->line);
        for (unsigned j=0;f->x64_no_sse && j<c->nargs;j++)
        if (f->call_args[c->arg_start+j].is_f64)
        return air_compile_fail(error,"call argument requires a disabled SSE register",v->line);
      }
    }
  }
  for (int i=0;i<f->npins;i++)
  if ((unsigned)f->pin_regs[i] >= 16 || air_x64_abi_reserved_gpr(&x64_abi,(unsigned)f->pin_regs[i]))
  return air_compile_fail(error,"invalid x86-64 register pin",0);
  if (AIR_X64_WIN64) {
    for (unsigned i=0;i<f->nv;i++)
    if (f->v[i].op == AIR_CALL && f->calls[f->v[i].aux].is_short)
    return air_compile_fail(error,"short-table calls are not implemented on Win64",(unsigned)f->v[i].line);
  }
  return 1;
}

static int x64_generate_allocated(AirFunction *f, AirAllocation *a, X64Layout *layout,
                                  AirMachineCode *out, AirRelocs *relocs,
                                  AirCompileError *error, X64Holes *holes) {
  AirOffsets off = {0};
  X64Stream code = {0};
  int ok = x64_generate_mode(f, a, layout, &off, &code, 0) &&
  air_begin_relocs(relocs, f, off.nblob_refs);
  if (ok && f->x64_opt_stats) {
    f->x64_opt_stats->remat_values = layout->remat_values;
    f->x64_opt_stats->spill_slots = a->slots;
  }
  if (ok && relocs) {
    for (unsigned i=0;i<off.nblob_refs;i++) {
      const X64BlobRef *r = &off.blob_refs[i];
      AirRelocKind k = r->is_short == X64_REF_REX_GOTPCRELX
          ? AIR_RELOC_X64_REX_GOTPCRELX :
      r->is_short == X64_REF_GOTTPOFF ? AIR_RELOC_X64_GOTTPOFF :
      r->is_short == X64_REF_TPOFF32 ? AIR_RELOC_X64_TPOFF32 :
      r->is_short == X64_REF_TLSGD ? AIR_RELOC_X64_TLSGD :
      r->is_short == 4 ? AIR_RELOC_X64_ABS32S :
      r->is_short == 3 ? AIR_RELOC_X64_ABS32 :
      r->is_short == 2 ? AIR_RELOC_X64_SHORT_CALL :
      r->is_short == 1 ? AIR_RELOC_X64_SHORT_ADDR : AIR_RELOC_X64_DATA;
      relocs->items[relocs->count++] = (AirReloc){
        k, r->site, (unsigned)r->data_idx, r->extra, 0
      };
    }
  }
  if (ok && f->x64_opt_stats) {
    extern void air_x64_notify_layout(const AirFunction *,const AirAllocation *,int32_t,
                                      const unsigned *,const unsigned *,const uint8_t *,size_t);
    air_x64_notify_layout(f,a,layout->var_base_disp,off.block,off.end,code.bytes,code.len);
  }
  if (ok) x64_compute_clobbers(f, a, layout);
  free(layout->arg_is_reg);
  free(layout->arg_loc);
  x64_layout_free_plans(layout);
  free(off.value);
  free(off.end);
  free(off.block);
  free(off.blob_refs);
  free(off.laddr_refs);
  if (!ok) {
    free(code.bytes);
    return air_compile_fail(error,code.unsupported ? "AIR opcode is not implemented on x86-64"
                                                   : "x86-64 code generation or relocation failed",
                            code.rejected_line);
  }
  f->x64_frame_base_disp = layout->frame_base_disp;
  *out = (AirMachineCode){code.bytes, code.len};
  return 1;
}

static int x64_codegen_assigned_ps(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                                   AirRelocs *relocs, AirCompileError *error,
                                   const int *assigned, unsigned nassigned, X64Holes *holes,
                                   AirPassState *ps) {
  if (!x64_validate_fn(f, error)) return 0;
  X64Layout layout = {0};
  layout.ps = (ps && ps->f == f) ? ps : NULL;
  if (!x64_allocate_mode(f, a, &layout, NULL, 0, assigned, nassigned, holes)) {
    free(layout.arg_is_reg);
    free(layout.arg_loc);
    x64_layout_free_plans(&layout);
    return air_compile_fail(error, "x86-64 code generation or relocation failed", 0);
  }
  return x64_generate_allocated(f, a, &layout, out, relocs, error, holes);
}

static int x64_codegen_assigned(AirFunction *f, AirAllocation *a, AirMachineCode *out,
                                AirRelocs *relocs, AirCompileError *error,
                                const int *assigned, unsigned nassigned, X64Holes *holes) {
  return x64_codegen_assigned_ps(f, a, out, relocs, error, assigned, nassigned, holes, NULL);
}
