/* Block renumbering for layout: permute basic blocks, then rebuild the value
 * array in the new order so every block stays one contiguous slice.
 *
 * AIR's AIR_JNZ and AIR_NEXT exits carry an implicit fallthrough edge to
 * block k+1. The permutation is therefore repaired with one empty AIR_JMP
 * trampoline whenever a conditional block's false successor is not adjacent,
 * and AIR_NEXT becomes an explicit AIR_JMP when its successor moved away.
 * AIR_LADDR targets, switch case maps, exit results and call-argument values
 * are all rewritten; the CFG is otherwise unchanged.
 *
 * air_renumber_blocks_postorder numbers blocks in reverse postorder from the
 * entry block. Plain postorder would put the entry last, while AIR backends
 * enter at block 0, so the postorder is reversed (the layout-oriented form,
 * which also gives fallthrough the successors-first order) and unreachable
 * blocks keep their original relative order at the end.
 *
 * Caller-owned block-indexed tables cannot be permuted here: functions with
 * PGO block counts/probabilities or an E2K block map are refused, and the
 * caller can renumber first. The pass leaves an already-postordered function
 * byte-for-byte untouched. */
#pragma once
#include "ir.h"
#include <stdlib.h>
#include <string.h>

/* order[new_index] = old_index; a permutation of [0, f->nb).
 * Returns 1 on success, 0 when the function is refused. */
static int air_renumber_blocks(AirFunction *f, const unsigned *order) {
  if (!f || !f->nb || !f->block || !order) return 0;
  if (f->block_counts || f->branch_prob || f->e2k_blocks || f->cir_hazard_certs) return 0;
  unsigned n = f->nb;
  unsigned char *seen = (unsigned char *)calloc(n, 1);
  unsigned *layout = (unsigned *)malloc(2u * n * sizeof *layout);
  unsigned *newidx = (unsigned *)malloc(n * sizeof *newidx);
  unsigned *vmap = f->nv ? (unsigned *)malloc(f->nv * sizeof *vmap) : NULL;
  AirValue *nv = f->nv ? (AirValue *)malloc(f->nv * sizeof *nv) : NULL;
  AirBlock *nblk = (AirBlock *)malloc(2u * n * sizeof *nblk);
  int identity = 1;
  if (!seen || !layout || !newidx || (f->nv && (!vmap || !nv)) || !nblk) goto fail;
  for (unsigned i = 0; i < n; i++) {
    if (order[i] >= n || seen[order[i]]) goto fail;
    seen[order[i]] = 1;
    if (order[i] != i) identity = 0;
  }
  /* Nothing to permute: keep the caller's arrays byte-identical. */
  if (identity) {
    free(seen); free(layout); free(newidx); free(vmap); free(nv); free(nblk);
    return 1;
  }
  /* Layout with fallthrough repair. layout entries below n are old block
   * indices; entries n + t are one-instruction trampolines jumping to t. */
  unsigned nlay = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned old = order[i];
    layout[nlay++] = old;
    AirExit ex = f->block[old].exit;
    if (ex == AIR_JNZ || ex == AIR_NEXT) {
      unsigned want = ex == AIR_JNZ ? air_jnz_false(&f->block[old], old) : old + 1;
      if (want >= n) goto fail; /* rejected by air_valid as well */
      if (i + 1 >= n || order[i + 1] != want) {
        if (ex == AIR_JNZ && !(f->block[old].flags & AIR_BLOCK_EXPLICIT_FALSE))
          layout[nlay++] = n + want;
        /* AIR_NEXT is materialized as AIR_JMP during the rebuild. */
      }
    }
  }
  for (unsigned p = 0; p < nlay; p++)
    if (layout[p] < n) newidx[layout[p]] = p;
  /* Copy values block by block in the new order; operands are block-local. */
  unsigned cur = 0;
  for (unsigned p = 0; p < nlay; p++) {
    if (layout[p] >= n) continue;
    const AirBlock *b = &f->block[layout[p]];
    for (unsigned i = b->start; i < b->end; i++) {
      vmap[i] = cur;
      nv[cur++] = f->v[i];
    }
  }
  if (cur != f->nv) goto fail;
  cur = 0;
  for (unsigned p = 0; p < nlay; p++) {
    unsigned ent = layout[p];
    if (ent >= n) {
      nblk[p] = (AirBlock){.start = cur, .end = cur, .target = newidx[ent - n],
                           .exit = AIR_JMP};
      continue;
    }
    const AirBlock *old = &f->block[ent];
    unsigned len = old->end - old->start;
    AirBlock b = *old;
    b.start = cur;
    b.end = cur + len;
    cur += len;
    if (air_exit_has_value(b.exit)) b.result = vmap[old->result];
    if (b.exit == AIR_JMP || b.exit == AIR_JNZ)
      b.target = newidx[old->target];
    if (b.exit == AIR_JNZ && (old->flags & AIR_BLOCK_EXPLICIT_FALSE))
      air_block_set_jnz_false(&b, newidx[old->target_false]);
    else if (b.exit == AIR_NEXT) {
      unsigned want = newidx[ent + 1];
      if (p + 1 == want) b.target = 0;
      else { b.exit = AIR_JMP; b.target = want; }
    }
    nblk[p] = b;
  }
  for (unsigned i = 0; i < f->nv; i++) {
    AirValue *v = &nv[i];
    int arity = air_arity(v->op);
    if (arity >= 1) v->a = vmap[v->a];
    if (arity >= 2) v->b = vmap[v->b];
    if (arity == 3) v->c = vmap[v->c];
    /* AIR_CALL has arity 0: its callee value lives in AirValue.a. */
    if (v->op == AIR_CALL && !f->calls[v->aux].is_short) v->a = vmap[v->a];
    if (v->op == AIR_LADDR) v->aux = (int)newidx[(unsigned)v->aux];
  }
  for (unsigned j = 0; j < f->ncall_args; j++)
    if (f->call_args[j].val < f->nv)
      f->call_args[j].val = vmap[f->call_args[j].val];
  for (unsigned j = 0; j < f->ncalls; j++)
    if (f->calls[j].has_vargc_val)
      f->calls[j].vargc_val = vmap[f->calls[j].vargc_val];
  for (unsigned s = 0; s < f->nswitches; s++)
    f->switches[s].default_block = newidx[f->switches[s].default_block];
  for (unsigned s = 0; s < f->nswitch_cases; s++)
    f->switch_cases[s].block = newidx[f->switch_cases[s].block];
  if (f->vcap > 0) free(f->v);
  if (f->bcap > 0) free(f->block);
  f->v = nv;
  f->vcap = f->nv;
  f->block = nblk;
  f->nb = nlay;
  f->bcap = nlay;
  free(seen); free(layout); free(newidx); free(vmap);
  return 1;
fail:
  free(seen); free(layout); free(newidx); free(vmap); free(nv); free(nblk);
  return 0;
}

/* The j-th successor of block k for a traversal that only needs coverage:
 * 0 = direct target / switch default, 1 = fallthrough, 2.. = switch cases. */
static int air_renumber_edge(const AirFunction *f, unsigned k, unsigned j,
                             unsigned *out) {
  const AirBlock *b = &f->block[k];
  switch (b->exit) {
  case AIR_JMP:
    if (j == 0) { *out = b->target; return 1; }
    return 0;
  case AIR_JNZ:
    if (j == 0) { *out = b->target; return 1; }
    if (j == 1) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < f->nb) { *out = ft; return 1; }
    }
    return 0;
  case AIR_NEXT:
    if (j == 0 && k + 1 < f->nb) { *out = k + 1; return 1; }
    return 0;
  case AIR_SWITCH: {
    const AirSwitch *s = &f->switches[b->target];
    if (j == 0) { *out = s->default_block; return 1; }
    if (j - 1 < s->count) {
      *out = f->switch_cases[s->start + j - 1].block;
      return 1;
    }
    return 0;
  }
  default:
    return 0;
  }
}

/* Reverse-postorder renumbering. Returns 1 on success, 0 when refused. */
static int air_renumber_blocks_postorder(AirFunction *f) {
  if (!f || !f->nb || !f->block) return 0;
  unsigned n = f->nb;
  unsigned *order = (unsigned *)malloc(n * sizeof *order);
  unsigned *stack = (unsigned *)malloc(n * sizeof *stack);
  unsigned *cursor = (unsigned *)calloc(n, sizeof *cursor);
  unsigned *post = (unsigned *)malloc(n * sizeof *post);
  unsigned char *seen = (unsigned char *)calloc(n, 1);
  if (!order || !stack || !cursor || !post || !seen) {
    free(order); free(stack); free(cursor); free(post); free(seen);
    return 0;
  }
  unsigned npost = 0, sp = 0;
  seen[0] = 1;
  stack[sp++] = 0;
  while (sp) {
    unsigned k = stack[sp - 1], s;
    if (air_renumber_edge(f, k, cursor[k], &s)) {
      cursor[k]++;
      if (!seen[s]) { seen[s] = 1; stack[sp++] = s; }
    } else {
      post[npost++] = k;
      sp--;
    }
  }
  unsigned m = 0;
  for (unsigned i = npost; i-- > 0;) order[m++] = post[i];
  for (unsigned k = 0; k < n; k++) if (!seen[k]) order[m++] = k;
  int ok = m == n && air_renumber_blocks(f, order);
  free(order); free(stack); free(cursor); free(post); free(seen);
  return ok;
}
