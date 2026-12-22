#ifndef AIWN_HOLYC_DECLTYPE_SHAPE_H
#define AIWN_HOLYC_DECLTYPE_SHAPE_H

/* Private scalar wire protocol for the two contextual type parsers.
 * This grammar accepts exactly (identifier) or (identifier()). A caller
 * resolves the captured identifier in its own symbol table, without
 * parsing or emitting a value expression. */
enum {
  AIWN_DT_OPEN, AIWN_DT_NAME, AIWN_DT_TAIL, AIWN_DT_CALL_CLOSE,
  AIWN_DT_TYPE_CLOSE, AIWN_DT_OBJECT, AIWN_DT_RESULT,
  AIWN_DT_IDENT=256, AIWN_DT_INVALID=-1
};

static inline int AiwnHolyCDeclTypeStep(unsigned state, unsigned token) {
  switch (state) {
  case AIWN_DT_OPEN: return token=='(' ? AIWN_DT_NAME : AIWN_DT_INVALID;
  case AIWN_DT_NAME: return token==AIWN_DT_IDENT ? AIWN_DT_TAIL : AIWN_DT_INVALID;
  case AIWN_DT_TAIL:
    if (token==')') return AIWN_DT_OBJECT;
    if (token=='(') return AIWN_DT_CALL_CLOSE;
    return AIWN_DT_INVALID;
  case AIWN_DT_CALL_CLOSE: return token==')' ? AIWN_DT_TYPE_CLOSE : AIWN_DT_INVALID;
  case AIWN_DT_TYPE_CLOSE: return token==')' ? AIWN_DT_RESULT : AIWN_DT_INVALID;
  default: return AIWN_DT_INVALID;
  }
}

#endif
