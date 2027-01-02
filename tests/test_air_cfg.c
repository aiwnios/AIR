#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#include <assert.h>

#include "air/block_licm.h"

#define TARGET(exit_, target_) { .exit = (exit_), .target = (target_) }
#define END(exit_) { .exit = (exit_) }
#define BIT(k) (UINT64_C(1) << (k))

static void check_diamond(void) {
  AirBlock blocks[] = {
    TARGET(AIR_JNZ, 3), TARGET(AIR_JMP, 4), TARGET(AIR_JMP, 4),
    END(AIR_NEXT), END(AIR_RET), END(AIR_JMPI), TARGET(AIR_JMP, 6),
  };
  AirFunction f = { .block = blocks, .nb = 7 };
  AirCfg cfg;
  assert(air_cfg_analyze(&f, &cfg));
  assert(cfg.reachable == (BIT(0) | BIT(1) | BIT(3) | BIT(4)));
  assert(!cfg.headers);
  const uint8_t dom[] = {0, 0, AIR_CFG_NO_BLOCK, 0, 0,
                        AIR_CFG_NO_BLOCK, AIR_CFG_NO_BLOCK};
  assert(!memcmp(cfg.idom, dom, sizeof dom));
  assert(air_cfg_dominator_chain(&cfg, 4) == (BIT(0) | BIT(4)));
  assert(!air_cfg_dominator_chain(&cfg, 6));
}

static void check_acyclic_predecessors(void) {
  AirBlock blocks[] = {
    TARGET(AIR_JNZ, 3), TARGET(AIR_JMP, 2), END(AIR_RET),
    TARGET(AIR_JMP, 2), TARGET(AIR_JMP, 2),
  };
  AirFunction f = {.block=blocks,.nb=5};
  uint64_t incoming=UINT64_MAX, full[AIR_CFG_MAX_BLOCKS];
  AirCfg cfg;
  /* The higher numbered B3 enters an already visited return. B4 is
   * unreachable and must not enter the proof despite the same target. */
  assert(air_cfg_walk_acyclic(&f,2,&incoming));
  assert(air_cfg_analyze_predecessors(&f,&cfg,full) && !cfg.headers);
  assert(incoming==full[2] && incoming==(BIT(1)|BIT(3)));
  blocks[3].target=0;
  assert(!air_cfg_walk_acyclic(&f,2,&incoming));
  assert(air_cfg_maybe_has_loop(&f) && incoming==(BIT(1)|BIT(3)));
}

static void check_exact_edges(void) {
  AirBlock blocks[] = {
    END(AIR_NEXT), TARGET(AIR_JNZ,3), TARGET(AIR_JMP,4),
    TARGET(AIR_JMP,4), TARGET(AIR_JNZ,1), END(AIR_RET), TARGET(AIR_JMP,4),
  };
  AirFunction f = {.block=blocks,.nb=7};
  AirCfg cfg;
  AirCfgEdgeFact edge;
  assert(air_cfg_analyze(&f,&cfg));
  assert(air_cfg_query_edge(&f,&cfg,0,1,&edge)&&edge.kind==AIR_CFG_EDGE_NEXT&&!edge.backedge);
  assert(air_cfg_query_edge(&f,&cfg,1,2,&edge)&&edge.kind==AIR_CFG_EDGE_NOT_TAKEN&&!edge.backedge);
  assert(air_cfg_query_edge(&f,&cfg,1,3,&edge)&&edge.kind==AIR_CFG_EDGE_TAKEN&&!edge.backedge);
  assert(air_cfg_query_edge(&f,&cfg,2,4,&edge)&&edge.kind==AIR_CFG_EDGE_JUMP&&!edge.backedge);
  assert(air_cfg_query_edge(&f,&cfg,3,4,&edge)&&edge.kind==AIR_CFG_EDGE_JUMP&&!edge.backedge);
  assert(air_cfg_query_edge(&f,&cfg,4,1,&edge)&&edge.kind==AIR_CFG_EDGE_TAKEN&&edge.backedge);
  assert(edge.from==4&&edge.to==1);
  assert(!air_cfg_query_edge(&f,&cfg,6,4,&edge)); /* Unreachable predecessor. */
  assert(!air_cfg_query_edge(&f,&cfg,4,3,&edge)); /* Reachable but not an edge. */
  blocks[1].target=2;
  assert(air_cfg_analyze(&f,&cfg));
  assert(!air_cfg_query_edge(&f,&cfg,1,2,&edge)); /* Two arms, one destination. */
  AirSwitchCase cases[]={{.key=123,.block=2}};
  AirSwitch table[]={{.count=1,.default_block=2}};
  f.switches=table; f.nswitches=1; f.switch_cases=cases; f.nswitch_cases=1;
  blocks[1].exit=AIR_SWITCH; blocks[1].target=0;
  assert(air_cfg_analyze(&f,&cfg)); /* A case and the default share a target. */
  assert(!air_cfg_query_edge(&f,&cfg,1,2,&edge));
  blocks[1].exit=AIR_JNZ; blocks[1].target=UINT32_MAX;
  assert(!air_cfg_analyze(&f,&cfg));
  assert(!air_cfg_query_edge(&f,&cfg,1,2,&edge));
  assert(edge.from==4&&edge.to==1&&edge.kind==AIR_CFG_EDGE_TAKEN&&edge.backedge);
}

static void check_nested_loops(void) {
  AirBlock blocks[] = {
    END(AIR_NEXT), TARGET(AIR_JNZ, 7),
    TARGET(AIR_JNZ, 5), TARGET(AIR_JNZ, 2), TARGET(AIR_JMP, 2),
    END(AIR_NEXT), TARGET(AIR_JMP, 1), END(AIR_RET),
  };
  AirFunction f = { .block = blocks, .nb = 8 };
  AirCfg cfg;
  assert(air_cfg_analyze(&f, &cfg));
  assert(cfg.reachable == 0xff);
  assert(cfg.headers == (BIT(1) | BIT(2)));
  assert(cfg.members[1] == 0x7e);
  assert(cfg.members[2] == (BIT(2) | BIT(3) | BIT(4)));
  assert(!cfg.members[3] && !cfg.members[7]);
  assert(cfg.entry_pred[1] == 0 && cfg.entry_pred[2] == 1);
  /* Outer entry is unconditional; the inner entry is a guard whose one
     arm enters the header, which is still a dedicated outside edge. */
  assert(cfg.dedicated_preheaders == (BIT(1) | BIT(2)));
  const uint8_t dom[] = {0, 0, 1, 2, 3, 2, 5, 1};
  assert(!memcmp(cfg.idom, dom, sizeof dom));
}

/* The generated rule owns an ordinary jump's target/next edit only.
 * A live effect stops the frozen chain; an address-taken block is not
 * renumbered, and the old conditional edit alone clears its result. */
static void check_generated_forwarding(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=19},
    {.op=AIR_X64_PAUSE,.type=AIR_U64,.line=701,.debug_location=81},
    {.op=AIR_LADDR,.type=AIR_U64,.aux=3,.line=703,.debug_location=83},
    {.op=AIR_IMM,.type=AIR_U64,.imm=37},
  };
  AirBlock b[] = {
    {.end=1,.exit=AIR_JNZ,.target=3,.result=0},
    {.start=1,.end=1,.exit=AIR_JMP,.target=3},
    {.start=1,.end=2,.exit=AIR_RET,.result=1},
    {.start=2,.end=2,.exit=AIR_JMP,.target=4},
    {.start=2,.end=3,.exit=AIR_JMP,.target=6},
    {.start=3,.end=4,.exit=AIR_JMPI,.result=3},
    {.start=4,.end=5,.exit=AIR_RET,.result=4},
  };
  int blines[] = {200, 201, 202, 203, 204, 205, 206};
  unsigned last[5], empty_next[7];
  unsigned exit_var[7]={UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX,
                       UINT32_MAX,UINT32_MAX,UINT32_MAX};
  uint64_t exit_imm[7]={0};
  AirFunction f={.v=v,.nv=5,.block=b,.nb=7,.argc=1,.block_lines=blines,.block_line_cap=7};
  AirAllocation a={.last=last};
  assert(air_valid(&f));
  for(unsigned k=0;k<f.nb;k++)air_liveness_block(&f,&a,&b[k]);
  air_thread_jumps(&f,&a,exit_var,exit_imm,empty_next);
  assert(air_valid(&f) && f.nb==7 && f.nv==5);
  assert(b[0].exit==AIR_JMP && b[0].target==4 && !last[0]);
  assert(b[1].exit==AIR_JMP && b[1].target==4);
  assert(b[3].exit==AIR_NEXT && !b[3].target);
  assert(empty_next[1]==3 && empty_next[3]==4 && empty_next[4]==UINT32_MAX);
  assert(last[2] && v[2].op==AIR_X64_PAUSE && v[2].debug_location==81);
  assert(b[5].exit==AIR_JMPI && b[5].result==3 && v[3].aux==3 &&
         v[3].debug_location==83);
  for(unsigned k=0;k<f.nb;k++)assert(air_block_line(&f,k)==200+(int)k);
}

static void check_layout_order(void) {
  AirBlock blocks[] = {
    TARGET(AIR_JMP, 3), TARGET(AIR_JMP, 3), END(AIR_TRAP),
    TARGET(AIR_JMP, 1),
  };
  AirFunction f = { .block = blocks, .nb = 4 };
  AirCfg cfg;
  assert(air_cfg_analyze(&f, &cfg));
  assert(cfg.headers == BIT(3) && cfg.idom[1] == 3);
  assert(cfg.members[3] == (BIT(1) | BIT(3)));

  blocks[1].exit = AIR_RET;
  assert(air_cfg_analyze(&f, &cfg));
  assert(!cfg.headers && !cfg.members[3]);

  blocks[0].exit = AIR_JNZ;
  blocks[0].target = 0;
  assert(air_cfg_analyze(&f, &cfg));
  assert(cfg.headers == BIT(0) && cfg.members[0] == BIT(0));
}

static void check_unsupported(void) {
  AirBlock blocks[] = {
    TARGET(AIR_JNZ, 2), TARGET(AIR_JMP, 2), TARGET(AIR_JMP, 1),
  };
  AirFunction f = { .block = blocks, .nb = 3 };
  AirCfg cfg;
  assert(!air_cfg_analyze(&f, &cfg));
  assert(air_cfg_maybe_has_loop(&f)); /* Two entries to a cycle. */
  blocks[2].exit = AIR_JMPI;
  assert(!air_cfg_analyze(&f, &cfg));
  assert(air_cfg_maybe_has_loop(&f));
  blocks[2].exit = AIR_NEXT;
  assert(!air_cfg_analyze(&f, &cfg));
  assert(air_cfg_maybe_has_loop(&f)); /* Missing fallthrough block. */
  blocks[2].exit = AIR_RET;
  f.nasms = 1;
  assert(!air_cfg_analyze(&f, &cfg));
  assert(air_cfg_maybe_has_loop(&f));
}

static void check_bound(void) {
  AirBlock blocks[AIR_CFG_MAX_BLOCKS + 1] = {{0}};
  unsigned last = AIR_CFG_MAX_BLOCKS - 1;
  blocks[last] = (AirBlock)TARGET(AIR_JMP, last - 1);
  AirFunction f = { .block = blocks, .nb = AIR_CFG_MAX_BLOCKS };
  AirCfg cfg;
  assert(air_cfg_analyze(&f, &cfg));
  assert(cfg.reachable == UINT64_MAX);
  assert(cfg.idom[last] == last - 1);
  assert(cfg.headers == BIT(last - 1));
  assert(cfg.members[last - 1] == (BIT(last) | BIT(last - 1)));
  f.nb++;
  assert(!air_cfg_analyze(&f, &cfg));
  assert(air_cfg_maybe_has_loop(&f));
}

/* One invariant multiply, one loop-carried variable, and a loop exit.
 * Changing the multiply's input in the loop must disable the rewrite. */
static void check_licm(int variant) {
  AirValue values[] = {
    {.op=AIR_ARG},
    {.op=AIR_VSET, .a=0},
    {.op=AIR_IMM, .imm=0},
    {.op=AIR_VSET, .a=2, .imm=1},
    {.op=AIR_VGET},
    {.op=AIR_IMM, .imm=193},
    {.op=AIR_MUL, .a=4, .b=5},
    {.op=AIR_VGET, .imm=1},
    {.op=AIR_ADD, .a=6, .b=7},
    {.op=AIR_VSET, .a=8, .imm=1},
    {.op=AIR_VGET, .imm=1},
    {.op=AIR_IMM, .imm=1000},
    {.op=AIR_ICMP, .a=10, .b=11, .aux=AIR_CC_ULT},
    {.op=AIR_VGET, .imm=1},
  };
  AirBlock blocks[] = {
    {.end=4, .exit=AIR_NEXT},
    {.start=4, .end=13, .exit=AIR_JNZ, .result=12, .target=1},
    {.start=13, .end=14, .exit=AIR_RET, .result=13},
  };
  if (variant == 1) values[9].imm = 0;
  if (variant == 2) values[6].op = AIR_SDIV;
  if (variant == 3) values[1].imm = 1; /* Input slot is not initialized. */
  AirFunction f = {.v=malloc(sizeof values), .nv=14, .vcap=14, .argc=1,
                   .block=blocks, .nb=3, .nvars=2, .varcap=2,
                   .vars=calloc(2, sizeof(AirVar))};
  AirAllocation a = {0};
  assert(f.v && f.vars);
  memcpy(f.v, values, sizeof values);
  assert(air_valid(&f) && air_optimize(&f, &a));
  assert(air_licm(&f, &a, 1) == !variant);
  assert(air_valid(&f));
  if (!variant) {
    assert(f.nvars == 3 && f.nv == 18);
    assert(blocks[0].end == 8 && blocks[1].start == 8);
    assert(f.v[6].op == AIR_MUL);
    assert(f.v[7].op == AIR_VSET && f.v[7].imm == 2 && f.v[7].a == 6);
    assert(f.v[10].op == AIR_VGET && f.v[10].imm == 2);
    assert(blocks[2].result == 17);
    assert(air_optimize(&f, &a) && air_valid(&f));
  }
  free(a.last); free(a.reg); free(a.spill); free(f.v); free(f.vars);
}

static void check_licm_frame(int variant) {
  AirValue values[] = {
    {.op=AIR_FRAME_ADDR, .imm=(uint64_t)-8},
    {.op=AIR_ARG},
    {.op=AIR_STORE, .a=0, .b=1, .aux=8},
    {.op=AIR_FRAME_ADDR, .imm=(uint64_t)-8},
    {.op=AIR_LOAD, .a=3, .aux=8},
    {.op=AIR_IMM, .imm=193},
    {.op=AIR_MUL, .a=4, .b=5},
    {.op=AIR_VSET, .a=6},
    {.op=AIR_VGET},
  };
  AirBlock blocks[] = {
    {.end=3, .exit=AIR_NEXT},
    {.start=3, .end=8, .exit=AIR_JNZ, .result=7, .target=1},
    {.start=8, .end=9, .exit=AIR_RET, .result=8},
  };
  if (variant == 1) values[7] = (AirValue){.op=AIR_STORE, .a=3, .b=6, .aux=8};
  if (variant == 2) values[2].aux = 4;
  if (variant == 3) values[7].a = 3; /* Address escapes into virtual state. */
  if (variant == 4) values[2].op = AIR_NOP; /* No dominating initialization. */
  if (variant >= 5) { values[2].aux = 4; values[4].aux = 4; }
  if (variant == 6) values[7] = (AirValue){.op=AIR_STORE, .a=3, .b=6, .aux=1};
  /* Branch uses the multiply in the original, so the load can only be
   * hoisted when the branch instead consumes the constant. */
  blocks[1].result = 5;
  AirFunction f = {.v=malloc(sizeof values), .nv=9, .vcap=9, .argc=1,
                   .block=blocks, .nb=3, .nvars=1, .varcap=1, .frame_size=8,
                   .vars=calloc(1, sizeof(AirVar))};
  AirAllocation a = {0};
  assert(f.v && f.vars);
  memcpy(f.v, values, sizeof values);
  /* Keep the synthetic back edge without letting constant folding remove
   * the fallthrough: liveness alone is sufficient for this unit fixture. */
  a.cap = f.nv;
  a.last = calloc(a.cap, sizeof *a.last);
  a.spill = calloc(a.cap, sizeof *a.spill);
  assert(a.last && a.spill && air_valid(&f));
  for (unsigned k = 0; k < f.nb; k++) air_liveness_block(&f, &a, &blocks[k]);
  int want = variant == 0 || variant == 5;
  assert(air_licm(&f, &a, variant >= 5 ? 2 : 1) == want);
  assert(air_valid(&f));
  if (want) {
    assert(f.v[4].op == AIR_LOAD);
    assert(f.v[9].op == AIR_NOP); /* No leftover original load. */
  }
  free(a.last); free(a.spill); free(f.v); free(f.vars);
}

/* Calls cannot see AIR virtual slots, but their explicit callee and
 * argument SSA references still have to be remapped after insertion. */
static void check_licm_call(void) {
  AirValue values[] = {
    {.op=AIR_ARG},
    {.op=AIR_VSET,.a=0},
    {.op=AIR_VGET},
    {.op=AIR_IMM,.imm=97},
    {.op=AIR_MUL,.a=2,.b=3},
    {.op=AIR_IMM,.imm=123},
    {.op=AIR_CALL,.a=5},
    {.op=AIR_VSET,.a=6,.imm=1},
    {.op=AIR_VGET,.imm=1},
  };
  AirCall call = {.nargs=1,.has_vargc_val=1,.vargc_val=3};
  AirCallArg arg = {.val=4};
  AirBlock blocks[] = {
    {.end=2,.exit=AIR_NEXT},
    {.start=2,.end=8,.exit=AIR_JNZ,.result=6,.target=1},
    {.start=8,.end=9,.exit=AIR_RET,.result=8},
  };
  AirFunction f = {.v=malloc(sizeof values),.nv=9,.vcap=9,.argc=1,
                   .block=blocks,.nb=3,.nvars=2,.varcap=2,
                   .vars=calloc(2,sizeof(AirVar)),.calls=&call,.ncalls=1,
                   .call_args=&arg,.ncall_args=1};
  AirAllocation a = {0};
  assert(f.v && f.vars);
  memcpy(f.v, values, sizeof values);
  assert(air_valid(&f) && air_optimize(&f, &a));
  assert(!air_licm(&f, &a, 1));
  assert(air_licm(&f, &a, 2));
  assert(air_valid(&f) && f.v[10].op == AIR_CALL && f.v[10].a == 9);
  assert(arg.val == 8 && call.vargc_val == 7 && f.v[arg.val].op == AIR_VGET);
  assert(air_optimize(&f, &a) && air_valid(&f));
  free(a.last); free(a.reg); free(a.spill); free(f.v); free(f.vars);
}

static void check_licm_frame_call(int mode, int trusted) {
  AirValue values[] = {
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_ARG},
    {.op=AIR_STORE,.a=0,.b=1,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_LOAD,.a=3,.aux=8},
    {.op=AIR_IMM,.imm=97},
    {.op=AIR_MUL,.a=4,.b=5},
    {.op=AIR_CALL},
    {.op=AIR_VSET,.a=6},
    {.op=AIR_VGET},
  };
  AirCall call = {.is_short=1,.frame_read_only=trusted};
  AirBlock blocks[] = {
    {.end=3,.exit=AIR_NEXT},
    {.start=3,.end=9,.exit=AIR_JNZ,.result=7,.target=1},
    {.start=9,.end=10,.exit=AIR_RET,.result=9},
  };
  AirFunction f = {.v=malloc(sizeof values),.nv=10,.vcap=10,.argc=1,
                   .block=blocks,.nb=3,.nvars=1,.varcap=1,.frame_size=8,
                   .vars=calloc(1,sizeof(AirVar)),.calls=&call,.ncalls=1};
  AirAllocation a = {0};
  assert(f.v && f.vars);
  memcpy(f.v, values, sizeof values);
  assert(air_valid(&f) && air_optimize(&f, &a));
  assert(air_licm(&f, &a, mode) == (mode == 3 && trusted ? 2 : 0));
  assert(air_valid(&f));
  if (mode == 3 && trusted) {
    assert(f.v[4].op == AIR_LOAD && f.v[9].op == AIR_NOP);
    assert(blocks[1].result == 12 && f.v[12].op == AIR_CALL);
  }
  free(a.last); free(a.reg); free(a.spill); free(f.v); free(f.vars);
}

/* Fixed point over physical block IDs, independent of DFS/RPO and the
 * production dominator tree. Removing dominance backedges from a reducible
 * graph must leave a DAG, so also check that the analysis declines correctly. */
static void check_cfg_against_oracle(const AirFunction *f) {
  uint64_t succ[64], pred[64]={0}, dom[64], loop[64]={0};
  uint64_t seen=1, work=1, headers=0;
  while (work) {
    unsigned k=air_cfg_take(&work);
    assert(air_cfg_successors(f,k,&succ[k]));
    uint64_t edges=succ[k];
    while (edges) {
      unsigned v=air_cfg_take(&edges);
      pred[v]|=BIT(k);
      if (!(seen&BIT(v))) work|=BIT(v);
      seen|=BIT(v);
    }
  }
  for (unsigned k=0;k<f->nb;k++) dom[k]=k&&((seen&BIT(k))!=0)?seen:BIT(0);
  int changed;
  do {
    changed=0;
    for (unsigned k=1;k<f->nb;k++) if (seen&BIT(k)) {
      uint64_t parents=pred[k], next=seen;
      while (parents) next&=dom[air_cfg_take(&parents)];
      next|=BIT(k);
      changed|=next!=dom[k];
      dom[k]=next;
    }
  } while (changed);
  uint64_t forward[64]={0};
  for (unsigned k=0;k<f->nb;k++) if (seen&BIT(k)) {
    uint64_t edges=succ[k];
    while (edges) {
      unsigned dst=air_cfg_take(&edges);
      if (dom[k]&BIT(dst)) {
        headers|=BIT(dst);
        loop[dst]|=BIT(k)|BIT(dst);
      } else {
        forward[dst]|=BIT(k);
      }
    }
  }
  uint64_t dag=seen;
  do {
    changed=0;
    for (unsigned k=0;k<f->nb;k++)
      if ((dag&BIT(k)) && !(forward[k]&dag)) {
        dag&=~BIT(k);
        changed=1;
      }
  } while (changed);
  AirCfg cfg;
  uint64_t actual_pred[64];
  memset(actual_pred,0xff,sizeof actual_pred);
  assert(air_cfg_analyze_predecessors(f,&cfg,actual_pred)==!dag);
  assert(air_cfg_maybe_has_loop(f)==(dag!=0 || headers!=0));
  if (dag) {
    for (unsigned k=0;k<64;k++) assert(actual_pred[k]==UINT64_MAX);
    return;
  }
  assert(!memcmp(actual_pred,pred,sizeof pred));
  assert(cfg.headers==headers && cfg.reachable==seen);
  for (unsigned k=0;k<f->nb;k++) {
    assert(air_cfg_dominator_chain(&cfg,k)==((seen&BIT(k))?dom[k]:0));
    if (seen&BIT(k)) {
      const AirBlock *b=&f->block[k];
      uint64_t edges=succ[k];
      while (edges) {
        unsigned dst=air_cfg_take(&edges);
        AirCfgEdgeFact edge;
        int duplicate=b->exit==AIR_JNZ&&b->target==k+1;
        assert(air_cfg_query_edge(f,&cfg,k,dst,&edge)==!duplicate);
        if (!duplicate) {
          assert(edge.from==k&&edge.to==dst&&edge.backedge==!!(dom[k]&BIT(dst)));
          assert(edge.kind==(b->exit==AIR_NEXT?AIR_CFG_EDGE_NEXT:
                            b->exit==AIR_JMP?AIR_CFG_EDGE_JUMP:
                            dst==k+1?AIR_CFG_EDGE_NOT_TAKEN:AIR_CFG_EDGE_TAKEN));
        }
      }
    }
    if (k && (seen&BIT(k))) {
      unsigned p=cfg.idom[k];
      assert(p<f->nb && (dom[k]&~BIT(k))==dom[p]);
    }
    if (headers&BIT(k)) {
      uint64_t prev;
      do {
        prev=loop[k];
        for (unsigned m=0;m<f->nb;m++)
          if (m!=k && (prev&BIT(m))) loop[k]|=pred[m];
      } while (prev!=loop[k]);
    }
    assert(cfg.members[k]==loop[k]);
  }
}

static uint32_t cfg_seed=UINT32_C(0xe14afd51);
static uint32_t cfg_step(void) {
  cfg_seed^=cfg_seed<<13; cfg_seed^=cfg_seed>>17; cfg_seed^=cfg_seed<<5;
  return cfg_seed;
}

static void check_random_cfgs(void) {
  AirBlock blocks[64];
  AirFunction f={.block=blocks};
  for (unsigned i=0;i<12000;i++) {
    f.nb=1+cfg_step()%64;
    for (unsigned k=0;k<f.nb;k++) {
      unsigned sel=cfg_step()%8;
      AirExit exit=sel<4?AIR_NEXT:sel<6?AIR_JNZ:sel<7?AIR_JMP:AIR_RET;
      if (k+1==f.nb && (exit==AIR_NEXT || exit==AIR_JNZ)) exit=AIR_JMP;
      unsigned target=cfg_step()%f.nb;
      if (i%2 && k+1<f.nb && (exit==AIR_JMP || exit==AIR_JNZ))
        target=k+1+target%(f.nb-k-1);
      blocks[k]=(AirBlock){.exit=exit,.target=target};
    }
    check_cfg_against_oracle(&f);
  }
}

static void check_licm_memory_guards(void) {
  AirValue v[]={{.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},{.op=AIR_IMM},
                {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0),.a=1,.b=0,.imm=8},{.op=AIR_IMM}};
  unsigned last[]={3,3,3,5};
  AirBlock b={.end=4,.exit=AIR_RET,.result=3};
  AirCall c={.is_short=1,.nargs=1};
  AirCallArg arg={.val=0};
  AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.calls=&c,.call_args=&arg};
  AirAllocation a={.last=last};
  assert(air_licm_frame_is_private(&f,&a)); /* Read the slot as memcpy source. */
  v[2].a=0; v[2].b=1;
  assert(air_licm_frame_is_private(&f,&a)); /* Writes are tracked separately. */
  last[2]=4;
  assert(!air_licm_frame_is_private(&f,&a)); /* No assumption on returned pointer. */
  v[2].op = AIR_MEMORY; v[2].aux = air_memory_aux(AIR_MEM_COMPARE_DIFFERENT, 0);
  assert(air_licm_frame_is_private(&f,&a)); /* Integer compare result may escape. */
  v[2].imm=129;
  assert(!air_licm_frame_is_private(&f,&a));
  v[2]=(AirValue){.op=AIR_STORE,.a=1,.b=0,.aux=8};
  assert(!air_licm_frame_is_private(&f,&a)); /* The address is stored as data. */
  v[2]=(AirValue){.op=AIR_CALL};
  assert(!air_licm_frame_is_private(&f,&a));
  c.nargs=0; c.has_vargc_val=1; c.vargc_val=0;
  assert(!air_licm_frame_is_private(&f,&a));
  c.has_vargc_val=0; c.is_short=0;
  assert(!air_licm_frame_is_private(&f,&a));
  v[2]=(AirValue){.op=AIR_ATOMIC_RMW,.a=0,.b=1,.aux=8};
  assert(!air_licm_frame_is_private(&f,&a));
  v[2].op=AIR_V128_BIN_MEM; v[2].c=1;
  assert(!air_licm_frame_is_private(&f,&a));
  v[2].op=AIR_NOP; b.result=0;
  assert(!air_licm_frame_is_private(&f,&a));
  AirValue div={.op=AIR_SDIV,.b=1,.type=AIR_I8};
  v[1].imm=256; assert(air_licm_cost(&f,&div,2)<0);
  v[1].imm=255; assert(air_licm_cost(&f,&div,2)<0);
  v[1].imm=3; assert(air_licm_cost(&f,&div,2)>0);

  /* Refuse huge inputs before walking metadata or constructing a CFG. */
  f.nb=3; f.ncall_args=10000;
  assert(!air_licm(&f,&a,3));
  f.nb=3; f.ncall_args=0; f.nswitches=1; f.nswitch_cases=10000;
  assert(!air_licm(&f,&a,3));
  f.nswitch_cases=1; f.nv=AIR_LICM_VALUES+1;
  assert(!air_licm(&f,&a,3));
}

static void check_unreachable_blocks(void) {
  AirValue values[] = {
    {.op=AIR_IMM,.imm=7},
    {.op=AIR_IMM,.imm=9},
  };
  AirBlock blocks[] = {
    {.end=1,.exit=AIR_RET,.result=0},
    {.start=1,.end=2,.exit=AIR_RET,.result=1},
  };
  AirFunction f = {.v=malloc(sizeof values),.nv=2,.vcap=2,
                   .block=blocks,.nb=2,.bcap=2};
  AirAllocation a = {0};
  assert(f.v);
  memcpy(f.v,values,sizeof values);
  /* The explicit opt-out keeps every block, so existing block indices stay
   * stable for callers that depend on them. */
  f.x64_opt_flags |= AIR_X64_OPT_NO_CFG_CLEANUP;
  assert(air_valid(&f) && air_optimize(&f,&a));
  assert(f.nb==2 && f.nv==2);
  /* The cleanup is on by default. */
  f.x64_opt_flags = 0;
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(f.nb==1 && f.nv==1 && f.block[0].start==0 && f.block[0].end==1);
  assert(f.v[0].op==AIR_IMM && f.v[0].imm==7);
  free(a.last); free(a.reg); free(a.spill); free(f.v);

  /* A LADDR keeps its target block: a computed jump may enter it. */
  AirValue kept_values[] = {
    {.op=AIR_IMM,.imm=0},
    {.op=AIR_LADDR,.type=AIR_U64,.aux=1},
    {.op=AIR_IMM,.imm=9},
  };
  AirBlock kept_blocks[] = {
    {.end=2,.exit=AIR_RET,.result=1},
    {.start=2,.end=3,.exit=AIR_RET,.result=2},
  };
  AirFunction g = {.v=malloc(sizeof kept_values),.nv=3,.vcap=3,
                   .block=kept_blocks,.nb=2,.bcap=2};
  AirAllocation ga = {0};
  assert(g.v);
  memcpy(g.v,kept_values,sizeof kept_values);
  assert(air_valid(&g) && air_optimize(&g,&ga) && air_valid(&g));
  assert(g.nb==2 && g.nv==3);
  free(ga.last); free(ga.reg); free(ga.spill); free(g.v);
}

int main(void) {
  check_licm_memory_guards();
  check_diamond();
  check_acyclic_predecessors();
  check_exact_edges();
  check_nested_loops();
  check_layout_order();
  check_generated_forwarding();
  check_unsupported();
  check_bound();
  check_unreachable_blocks();
  check_random_cfgs();
  for (int i = 0; i != 4; i++) check_licm(i);
  for (int i = 0; i != 7; i++) check_licm_frame(i);
  check_licm_call();
  check_licm_frame_call(2, 1);
  check_licm_frame_call(3, 0);
  check_licm_frame_call(3, 1);
  return 0;
}
