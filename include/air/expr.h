/* Shared expression-parser core.
 *
 * Dialects supply operator classification and node construction; this header
 * owns the precedence-climbing control flow (prefix, infix, postfix and
 * right-associative operators) so the C and HolyC frontends can drive their
 * own AST/CIR from one algorithm. Operand handles are dialect-owned ids
 * (an Expr * index, a CIR index, ...); the core never inspects them.
 */
#pragma once

#include "air/token.h"

typedef struct AirExprOp {
  int64_t prec;       /* dialect precedence */
  bool right_assoc;
  bool postfix;       /* consumes the left operand only */
  unsigned id;        /* dialect operator code */
} AirExprOp;

typedef struct AirExprDialect {
  void *ctx;
  /* Precedence polarity. C numbers operators so that a larger number binds
   * tighter; HolyC's historical table is the other way round (comma has the
   * largest number, unary operators the smallest). */
  bool smaller_binds_tighter;
  /* The token at the cursor, or NULL at end of input. */
  const AirToken *(*current)(void *ctx);
  /* Consume the current token. */
  void (*advance)(void *ctx, const AirToken *t);
  /* Classify a token in operand position as a prefix operator. */
  int (*prefix)(void *ctx, const AirToken *t, AirExprOp *out);
  /* Classify a token after an operand as infix or postfix. */
  int (*infix)(void *ctx, const AirToken *t, AirExprOp *out);
} AirExprDialect;

typedef int64_t AirExprId;

typedef struct AirExprHooks {
  /* Parse a primary (or any construct the dialect treats as an atom). */
  int (*primary)(void *ctx, AirExprId *out);
  int (*prefix)(void *ctx, const AirExprOp *op, const AirToken *at,
                AirExprId operand, AirExprId *out);
  int (*infix)(void *ctx, const AirExprOp *op, const AirToken *at,
               AirExprId lhs, AirExprId rhs, AirExprId *out);
  int (*postfix)(void *ctx, const AirExprOp *op, const AirToken *at,
                 AirExprId operand, AirExprId *out);
} AirExprHooks;

/* Shunting-yard reduction decision: pop a stacked operator when it binds at
 * least as tightly as the incoming one, except that an equal-precedence
 * right-associative stacked operator stays. `greater_binds_tighter` is the
 * dialect's precedence polarity; HolyC numbers operators the other way
 * (comma has the largest number, shift the smallest). */
static inline int air_expr_reduce(const AirExprOp *stacked,
                                  const AirExprOp *incoming,
                                  bool greater_binds_tighter) {
  if (greater_binds_tighter ? stacked->prec < incoming->prec
                           : stacked->prec > incoming->prec)
    return 0;
  if (stacked->prec == incoming->prec && stacked->right_assoc)
    return 0;
  return 1;
}

/* Would an operator with this precedence be accepted at this minimum? */
static inline bool air_expr_binds(int64_t prec, int64_t min_prec,
                                  bool smaller_binds_tighter) {
  return smaller_binds_tighter ? prec <= min_prec : prec >= min_prec;
}

/* Minimum precedence for the operand of `op`: an equal-precedence operator
 * joins a right-associative operand, and is excluded for a left-associative
 * one. With HolyC's polarity "tighter" is the smaller number. */
static inline int64_t air_expr_operand_min(const AirExprOp *op,
                                           bool smaller_binds_tighter) {
  if (smaller_binds_tighter)
    return op->prec - (op->right_assoc ? 0 : 1);
  return op->prec + (op->right_assoc ? 0 : 1);
}

/* The minimum precedence that admits every operator, for a fresh
 * expression. */
static inline int64_t air_expr_min_all(bool smaller_binds_tighter) {
  return smaller_binds_tighter ? INT64_MAX : 0;
}

/* Parse one expression with operators accepted at min_prec. Returns nonzero
 * on success. Callbacks return nonzero on success. */
static inline int air_expr_parse(const AirExprDialect *d,
                                 const AirExprHooks *h, int64_t min_prec,
                                 AirExprId *out) {
  void *ctx = d->ctx;
  AirExprId lhs;
  AirExprOp op;
  const AirToken *t = d->current(ctx);
  if (t && d->prefix(ctx, t, &op)) {
    d->advance(ctx, t);
    AirExprId operand;
    if (!air_expr_parse(d, h, air_expr_operand_min(&op, d->smaller_binds_tighter),
                        &operand))
      return 0;
    if (!h->prefix(ctx, &op, t, operand, &lhs))
      return 0;
  } else if (!h->primary(ctx, &lhs))
    return 0;
  for (;;) {
    t = d->current(ctx);
    if (!t || !d->infix(ctx, t, &op) ||
        !air_expr_binds(op.prec, min_prec, d->smaller_binds_tighter))
      break;
    d->advance(ctx, t);
    if (op.postfix) {
      if (!h->postfix(ctx, &op, t, lhs, &lhs))
        return 0;
      continue;
    }
    AirExprId rhs;
    if (!air_expr_parse(d, h, air_expr_operand_min(&op, d->smaller_binds_tighter),
                        &rhs))
      return 0;
    if (!h->infix(ctx, &op, t, lhs, rhs, &lhs))
      return 0;
  }
  *out = lhs;
  return 1;
}
