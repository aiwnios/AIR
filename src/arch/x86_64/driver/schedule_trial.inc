static void x64_trace_sched(AirFunction *f,AirSchedStats tbaa_stats,AirPassState *ps) {
  unsigned vranges = 0;
  AirAaFacts tfa_local = {0};
  const AirAaFacts *tfa = NULL;
  if (f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) {
    if (ps && ps->f == f) tfa = air_ps_aa(ps);
    else if (air_aa_facts_build(f, &tfa_local)) tfa = &tfa_local;
  }
  for (unsigned vi=0;vi<f->nv;vi++) {
    AirAaAccess wrds[3], wwr;
    unsigned wnrd = 0;
    int whw = 0;
    if (air_aa_v128_frame_access_ex(tfa,f,vi,NULL)||
         (tfa&&air_aa_wide_op_accesses(tfa,f,vi,wrds,&wnrd,&wwr,&whw)))
    vranges++;
  }
  air_aa_facts_dispose(&tfa_local);
  fprintf(stderr,"TBAA_AA forwarded=%u edges=%u regions=%u type_edges=%u vector_ranges=%u\n",
            tbaa_stats.aa_loads_forwarded,tbaa_stats.aa_edges_skipped,
            tbaa_stats.apter64_regions+tbaa_stats.csr_regions,
            tbaa_stats.tbaa_edges_skipped,vranges);
}
/* Scheduler mutation journal. Its optimizer can compact AIR, renumber shared
 * argument tables, and forward memory into AirVar reads. Closed raw labels
 * acquire machine offsets during emission. Restore the complete write set
 * on *any* decline before running the baseline scheduler, including OOM. */
typedef struct {
  void *ptr;
  size_t len;
} X64RaSlice;
static int x64_trial_schedule(AirFunction *f,AirAllocation *a,const AirSchedTarget *base,
                              AirSchedMode mode,AirCrossRequest *req,AirMachineCode *out,
                              AirRelocs *relocs,int trace,AirPassState *ps,
                              const AirCrossSourceView *view,AirCsrRequestFlags csr_flags) {
  AirSchedStats stats = {0};
  uint8_t *save = NULL;
  AirSchedResidency *pressure = NULL;
  int ok = 0;
  if (!x64ra_fits_shape(f->nv,f->nb,f->nvars,0)||f->nb<2u)goto done;
  for (unsigned j=0;j<f->nvars;j++)if (f->vars[j].type==AIR_SVEC&&!air_var_vec_bytes(&f->vars[j]))goto done;
  for (unsigned j=0;j<f->nv;j++)if (f->v[j].type==AIR_SVEC&&!air_val_vec_bytes(&f->v[j]))goto done;
  AirFlow *g = NULL;
  if (!x64_cross_prepare_ps(ps, f, 0, 1, &g))goto done;
  const X64RegionFreq *rf = air_ps_freq_mode(ps, 1);
  if (!rf || !rf->consistent)goto done;
  if (!a->last||a->cap<f->nv||a->bcap<f->nb)goto done;
  AirFunction prior = *f;
  AirX64OptStats prior_stats = {0};
  if (f->x64_opt_stats)prior_stats = *f->x64_opt_stats;
#define X64_SLICE(p,n) {(void*)(p),(p)?sizeof *(p)*(size_t)(n):0}
  X64RaSlice slices[] = {
    X64_SLICE(f->v,f->nv), X64_SLICE(f->block,f->nb), X64_SLICE(f->calls,f->ncalls),
    X64_SLICE(f->call_args,f->ncall_args), X64_SLICE(f->vars,f->nvars),
    X64_SLICE(f->asms,f->nasms), X64_SLICE(a->last,f->nv), X64_SLICE(a->uses,f->nv),
    X64_SLICE(a->block_flags,f->nb)
  };
#undef X64_SLICE
  unsigned n = sizeof slices / sizeof slices[0];
  size_t bytes = 0;
  for (unsigned i=0;i<n;i++) {
    if (slices[i].len>SIZE_MAX-bytes)goto done;
    bytes += slices[i].len;
  }
  save = malloc(bytes);
  if (!save)goto done;
  for (size_t i=0,k=0;i<n;i++)if (slices[i].len) {
    memcpy(save+k,slices[i].ptr,slices[i].len);
    k += slices[i].len;
  }
  pressure = x64ra_sched_pressure(f,a,g,rf);
  AirSchedTarget target = *base;
  target.gpr_limit = 11;
  target.fpr_limit = 14;
  target.pass_state = ps;
  const uint8_t *mask = air_flow_schedule_mask(f,g);
  int sched = air_schedule_with_residency(f,a,&target,mode,trace?&stats:NULL,mask,pressure);
  memset(g->queued,0,g->n);
  if (sched) {
    if (air_cross_refresh_flow_mode(f, g, ps->flow_vcap, 1))
    ps->flow_values_dirty = 0;
    else
    air_pass_invalidate(ps, AIR_MUT_CFG);
    if (x64_cross_try_mode(f, req, out, relocs, 0, ps, view,csr_flags)) {
      if (trace) x64_trace_sched(f, stats, ps);
      ok = 1;
    }
  }
  if (!ok) {
    *f = prior;
    if (f->x64_opt_stats)*f->x64_opt_stats = prior_stats;
    for (size_t i=0,k=0;i<n;i++)if (slices[i].len) {
      memcpy(slices[i].ptr,save+k,slices[i].len);
      k += slices[i].len;
    }
    air_pass_invalidate(ps, AIR_MUT_VALUES | AIR_MUT_MEM);
    if (getenv("AIR_RA_TRACE"))fprintf(stderr,"ssa-schedule rollback fn=%s bytes=%zu\n",req->trace_name?req->trace_name:"?",bytes);
  }
  done : free(save);
  free(pressure);
  return ok;
}
