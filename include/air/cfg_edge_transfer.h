/* Explicit checked edge transfers, not part of the default optimizer. */
#pragma once
#include <stdbool.h>
#include "block_cfg.h"

enum { AIR_CFG_TRANSFER_LIMIT = 1024 };

typedef struct {
  AirCfgEdgeFact edge;
  unsigned slot, definition, value;
  AirType type;
} AirCfgSlotInput;

static inline bool air_cfg_transfer_type(AirType t) {
  return t==AIR_I64 || t==AIR_U64 || t==AIR_BOOL;
}

/* The only admitted mutable state is addressless virtual slots. This is a
 * bounded effect admission gate, not a memory alias analysis: no frame/data
 * addresses, reads, writes, calls, unknown control or observable debug/PGO
 * metadata qualify. An AIR argument may carry any bits; the admitted ops
 * cannot dereference a pointer or expose the address of an AirVar. */
static inline bool air_cfg_slot_graph_supported_mode(const AirFunction *f,bool retain_volatile) {
  if (!f || !f->block || !f->v || !f->vars || !f->nb ||
      f->nb>AIR_CFG_MAX_BLOCKS || !f->nv || f->nv>AIR_CFG_TRANSFER_LIMIT ||
      !f->nvars || f->nvars>AIR_CFG_TRANSFER_LIMIT || f->nasms || f->npins ||
      f->ncalls || f->ncall_args || f->nswitches || f->nswitch_cases ||
      f->has_setjmp || f->x64_gnu_setjmp || f->x64_cfi || f->x64_debug ||
      f->x64_place_raw || f->block_counts || f->branch_prob || f->e2k_blocks ||
      f->e2k_stats || f->bc_fail_fn || f->sysv_ret_abi || f->ret_f64 ||
      f->is_vararg || f->param_stack)
    return false;
  for (unsigned k=0;k<f->nb;k++)
    if (f->block[k].exit==AIR_SWITCH || f->block[k].exit==AIR_JMPI) return false;
  /* The array and operand bounds are checked before inspecting slot operands. */
  if (!f->skip_verify && !air_valid(f)) return false;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    /* Bridge-only mode may leave a validated integer volatile access in
     * place. It cannot name a virtual slot. Strict edge-transfer callers
     * still admit no memory, and neither mode admits pointer creation. */
    if ((!air_edge_pure(v->op) && v->op!=AIR_VSET &&
         !(retain_volatile && air_mem_is_volatile(v))) ||
        !air_cfg_transfer_type(v->type) || v->symbol_kind || v->debug_location)
      return false;
    if (v->op==AIR_ARG && f->param_f64 && f->param_f64[v->imm]) return false;
    if (v->op==AIR_IMM && v->type==AIR_BOOL && v->imm>1) return false;
    if ((v->op==AIR_VSET || v->op==AIR_VGET) &&
        (v->type!=f->vars[v->imm].type ||
         (v->op==AIR_VSET && f->v[v->a].type!=v->type)))
      return false;
  }
  return true;
}

static inline bool air_cfg_slot_graph_supported(const AirFunction *f) {
  return air_cfg_slot_graph_supported_mode(f,false);
}

/* On an already-validated named edge, only a real local definition in the
 * source is an input fact. A missing definition (including one inherited
 * through a join or a loop) is unknown. Indexes are local to the source;
 * this does not make the SSA value legal to use as an operand in the target. */
static inline bool air_cfg_find_slot_input(const AirFunction *f,
                                           const AirCfgEdgeFact *edge,
                                           unsigned slot,AirCfgSlotInput *out) {
  if (slot>=f->nvars || !air_cfg_transfer_type(f->vars[slot].type)) return false;
  const AirBlock *b=&f->block[edge->from];
  for (unsigned i=b->end;i>b->start;) {
    const AirValue *v=&f->v[--i];
    if (v->op!=AIR_VSET || v->imm!=slot) continue;
    *out=(AirCfgSlotInput){*edge,slot,i,v->a,v->type};
    return true;
  }
  return false;
}

/* Read-only: same unmodified function as the successful AirCfg analysis.
 * Every execution of this one physical edge carries the selected source's
 * last VSET. This makes no claim about other predecessors or value equality
 * with their inputs. False leaves out untouched. */
static inline bool air_cfg_query_slot_input(const AirFunction *f,const AirCfg *cfg,
                                            unsigned from,unsigned to,unsigned slot,
                                            AirCfgSlotInput *out) {
  AirCfgEdgeFact edge;
  return out && cfg && air_cfg_slot_graph_supported(f) &&
         air_cfg_query_edge(f,cfg,from,to,&edge) &&
         air_cfg_find_slot_input(f,&edge,slot,out);
}

typedef struct {
  const AirFunction *owner;
  AirCfgSlotInput input;
  AirCfgEdgeFact latch;
  unsigned condition,reset,read;
  AirType condition_type;
  uint64_t bits;
} AirCfgSlotLatch;

/* Real checked consumer: on one taken edge only, a two-instruction latch
 * writes exactly the typed literal already reaching its slot. A header read
 * demonstrates a live-in; other predecessors may still need that write.
 * Neither instructions nor virtual-slot mappings are copied to new blocks. */
static inline bool air_cfg_prove_same_slot_latch(const AirFunction *f,unsigned source,
                                                 AirCfgSlotLatch *out) {
  if (!out || !air_cfg_slot_graph_supported(f) || source>=f->nb) return false;
  const AirBlock *src=&f->block[source];
  if (src->exit!=AIR_JNZ || src->target==source || src->target==air_jnz_false(src,source)) return false;
  unsigned via=src->target;
  const AirBlock *mid=&f->block[via];
  if (mid->exit!=AIR_JMP || air_block_line(f, via) || mid->end-mid->start!=2) return false;
  unsigned head=mid->target;
  if (head==source || head==via || head==source+1) return false;
  const AirValue *lit=&f->v[mid->start], *reset=lit+1;
  if (lit->op!=AIR_IMM || reset->op!=AIR_VSET || reset->a!=mid->start ||
      lit->line || reset->line)
    return false;
  unsigned slot=(unsigned)reset->imm;
  const AirBlock *header=&f->block[head];
  unsigned read=header->start;
  for (;read<header->end;read++) {
    const AirValue *v=&f->v[read];
    if ((v->op==AIR_VGET || v->op==AIR_VSET) && v->imm==slot) break;
  }
  if (read==header->end || f->v[read].op!=AIR_VGET) return false;

  AirCfg cfg;
  AirCfgEdgeFact selected,latch;
  AirCfgSlotInput input;
  if (!air_cfg_analyze(f,&cfg) ||
      !air_cfg_query_edge(f,&cfg,source,via,&selected) ||
      selected.kind!=AIR_CFG_EDGE_TAKEN ||
      !air_cfg_query_edge(f,&cfg,via,head,&latch) ||
      latch.kind!=AIR_CFG_EDGE_JUMP || !latch.backedge ||
      !(cfg.headers&air_cfg_bit(head)) ||
      !(cfg.members[head]&air_cfg_bit(source)) ||
      !air_cfg_find_slot_input(f,&selected,slot,&input))
    return false;
  const AirValue *value=&f->v[input.value];
  if (value->op!=AIR_IMM || value->type!=lit->type || value->imm!=lit->imm)
    return false;
  *out=(AirCfgSlotLatch){.owner=f,.input=input,.latch=latch,.condition=src->result,
                         .reset=mid->start+1,.read=read,
                         .condition_type=f->v[src->result].type,.bits=lit->imm};
  return true;
}

static inline bool air_cfg_edge_equal(AirCfgEdgeFact a,AirCfgEdgeFact b) {
  return a.from==b.from && a.to==b.to && a.kind==b.kind && a.backedge==b.backedge;
}

/* Revalidate the live graph before editing; any relevant changed edge,
 * definition, literal, slot type, read, condition or effects decline. A
 * proof is not a cache key or a license to consume a different CFG. */
static inline bool air_cfg_commit_same_slot_latch(AirFunction *f,const AirCfgSlotLatch *p) {
  AirCfgSlotLatch now;
  if (!p || p->owner!=f || !air_cfg_prove_same_slot_latch(f,p->input.edge.from,&now) ||
      !air_cfg_edge_equal(p->input.edge,now.input.edge) ||
      !air_cfg_edge_equal(p->latch,now.latch) ||
      p->input.slot!=now.input.slot || p->input.definition!=now.input.definition ||
      p->input.value!=now.input.value || p->input.type!=now.input.type ||
      p->condition!=now.condition || p->condition_type!=now.condition_type ||
      p->reset!=now.reset || p->read!=now.read || p->bits!=now.bits)
    return false;
  f->block[now.input.edge.from].target=now.latch.to;
  return true;
}
