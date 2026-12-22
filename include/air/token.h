/* Shared token record and token-stream interface for the C and HolyC
 * frontends.
 *
 * Tok is this record in the C frontend (compiler/c23/frontend/fe.h), and the
 * HolyC C bootstrap lexer keeps one in CLexer for the token it last
 * returned. The record carries the fields the C preprocessing token needs
 * (spelling, source location, pragma/ISA payloads) plus neutral slots the
 * HolyC producer fills with its TK_* code and numeric value. HolyC-specific
 * state -- the file/include stack, macro expansion, inline directives and
 * the hash-table keyword cache -- stays in CLexer/CLexFile.
 *
 * `text` is producer-owned and must outlive the token. The C frontend points
 * it at immutable spellings; the HolyC frontend points it at the lexer's
 * name/literal buffer. `len` is nonzero only when the producer exposes a
 * bounded span instead of a NUL-terminated spelling.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct AirSourceLoc {
  const char *path;
  unsigned line, column;
} AirSourceLoc;

typedef enum AirTokenKind {
  AIR_TOKEN_EOF = 0,
  AIR_TOKEN_IDENT,
  AIR_TOKEN_NUMBER,
  AIR_TOKEN_STRING,
  AIR_TOKEN_CHARACTER,
  AIR_TOKEN_PUNCT,
  AIR_TOKEN_NL,
  AIR_TOKEN_HEADER,
  AIR_TOKEN_COMMENT,
  AIR_TOKEN_PRAGMA,
  AIR_TOKEN_X64_TARGET_PRAGMA,
  AIR_TOKEN_ERR,
  AIR_TOKEN_OTHER
} AirTokenKind;

typedef struct AirToken {
  AirTokenKind kind;
  unsigned char pack; /* #pragma pack value, C only */
  bool spaced, source_start, system_header;
  unsigned char x64_isa; /* x86-64 ISA feature mask, C only */
  /* Only UCN identifiers need a second string. If set, text is the
     semantic UTF-8 name followed by NUL, the original spelling, and NUL. */
  bool has_spelling;
  const char *text;
  AirSourceLoc loc;
  /* Source-location builtins use the outermost macro invocation's end. */
  unsigned expansion_line, expansion_column;
  /* Producer payload. The C stream leaves these zero; HolyC records the
     token code and a converted literal value. */
  int32_t code;
  uint32_t len; /* bounded text length, or zero for NUL-terminated text */
  union {
    int64_t i64;
    double f64;
  } value;
} AirToken;

/* A stream is a vtable plus producer state. `peek` returns the current token
 * without consuming it (initially the last one returned by `next`), `next`
 * advances and returns the new token or NULL at end of stream, and `unget`
 * retracts one `next` when the producer supports it. HolyC's pull lexer has
 * one token of lookahead already, so its unget is not available. */
typedef struct AirTokenStream AirTokenStream;
typedef struct AirTokenStreamOps {
  const AirToken *(*peek)(AirTokenStream *s);
  const AirToken *(*next)(AirTokenStream *s);
  void (*unget)(AirTokenStream *s);
} AirTokenStreamOps;
struct AirTokenStream {
  const AirTokenStreamOps *ops;
  void *state;
};

/* Vector adapter: the shape of C Tokens (and of any materialized HolyC run). */
typedef struct AirTokenVectorState {
  AirToken *data;
  size_t len, pos;
} AirTokenVectorState;

static inline const AirToken *air_token_vector_peek(AirTokenStream *s) {
  AirTokenVectorState *v = s->state;
  return v->pos < v->len ? &v->data[v->pos] : NULL;
}
static inline const AirToken *air_token_vector_next(AirTokenStream *s) {
  AirTokenVectorState *v = s->state;
  return v->pos < v->len ? &v->data[v->pos++] : NULL;
}
static inline void air_token_vector_unget(AirTokenStream *s) {
  AirTokenVectorState *v = s->state;
  if (v->pos)
    --v->pos;
}
static const AirTokenStreamOps air_token_vector_ops = {
    air_token_vector_peek, air_token_vector_next, air_token_vector_unget};

static inline AirTokenStream
air_token_stream_vector(AirTokenVectorState *state, AirToken *data,
                        size_t len) {
  state->data = data;
  state->len = len;
  state->pos = 0;
  return (AirTokenStream){&air_token_vector_ops, state};
}

static inline const AirToken *air_token_stream_peek(AirTokenStream *s) {
  return s->ops->peek(s);
}
static inline const AirToken *air_token_stream_next(AirTokenStream *s) {
  return s->ops->next(s);
}
static inline void air_token_stream_unget(AirTokenStream *s) {
  if (s->ops->unget)
    s->ops->unget(s);
}

static inline bool air_token_kind_is_punct(const AirToken *t) {
  return t && t->kind == AIR_TOKEN_PUNCT;
}
