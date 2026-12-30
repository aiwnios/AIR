/* Block renumbering for layout: permute basic blocks, then rebuild the value
 * array in the new order so every block stays one contiguous slice.
 *
 * AIR_JNZ carries an explicit false target when its false successor is no
 * longer adjacent after permutation (no synthetic AIR_JMP trampolines are
 * inserted), while AIR_NEXT becomes an explicit AIR_JMP when its successor
 * moved away. AIR_LADDR targets, switch case maps, exit results and
 * call-argument values are all rewritten; the CFG is otherwise unchanged.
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
#include "block_ir.h"
#include <stdlib.h>
#include <string.h>

/* order[new_index] = old_index; a permutation of [0, f->nb).
 * Permutes via AirBlockStore in a single O(nv + nb) commit pass.
 * Returns 1 on success, 0 when the function is refused. */
static int air_renumber_blocks(AirFunction *f, const unsigned *order) {
  if (!f || !f->nb || !f->block || !order) return 0;
  if (f->block_counts || f->branch_prob || f->e2k_blocks || f->cir_hazard_certs) return 0;
  unsigned n = f->nb;
  unsigned char *seen = (unsigned char *)calloc(n, 1);
  uint32_t *newidx = (uint32_t *)malloc(n * sizeof *newidx);
  int identity = 1;
  if (!seen || !newidx) {
    free(seen); free(newidx);
    return 0;
  }
  for (unsigned i = 0; i < n; i++) {
    if (order[i] >= n || seen[order[i]]) {
      free(seen); free(newidx);
      return 0;
    }
    seen[order[i]] = 1;
    if (order[i] != i) identity = 0;
  }
  /* Nothing to permute: keep the caller's arrays byte-identical. */
  if (identity) {
    free(seen); free(newidx);
    return 1;
  }
  /* Validate fallthrough edges and build old -> new block map. */
  for (unsigned i = 0; i < n; i++) {
    unsigned old = order[i];
    AirExit ex = f->block[old].exit;
    if (ex == AIR_JNZ) {
      if (air_jnz_false(&f->block[old], old) >= n) {
        free(seen); free(newidx);
        return 0;
      }
    } else if (ex == AIR_NEXT) {
      if (old + 1 >= n) {
        free(seen); free(newidx);
        return 0;
      }
    }
    newidx[old] = i;
  }
  AirBlockStore bs;
  int ok = air_bstore_from_fn(&bs, f);
  if (ok) {
    /* Normalize AIR_JNZ false flags after permutation: clear EXPLICIT_FALSE
     * when the false target becomes physically adjacent (p + 1). */
    ok = air_bstore_commit_ex(&bs, f, newidx, n, NULL);
    air_bstore_free(&bs);
  }
  if (ok) {
    for (unsigned p = 0; p < n; p++) {
      AirBlock *b = &f->block[p];
      if (b->exit == AIR_JNZ && air_jnz_false(b, p) == p + 1u)
        air_block_clear_jnz_false(b);
    }
  }
  free(seen);
  free(newidx);
  return ok;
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
