static bool special(const char *s) {
  /* defined() first filters these names through maybe_builtin_spelling. */
  static const char *const names[] = {
    "__LINE__", "__FILE__", "__FILE_NAME__", "__COUNTER__", "__BASE_FILE__",
    "__INCLUDE_LEVEL__", "__has_embed", "__has_include", "__has_include_next",
    "__has_c_attribute", "__has_cpp_attribute", "__has_attribute",
    "__has_builtin", "__has_feature", "__has_extension", "__is_identifier", NULL
  };
  for (size_t i = 0; names[i]; i++)
  if (!strcmp(names[i], s))
  return true;
  return false;
}
typedef struct {
  uint64_t x;
  bool uns;
} Val;
typedef struct {
  PToken *p;
  SrcLoc loc;
  bool c23, gnu, short_wchar, unsigned_char;
  const FeOptions *options;
  bool warn_undef;
} ExprCursor;
static bool eat(ExprCursor *c, const char *s) {
  if (c->p && fe_eq(c->p->t, s)) {
    c->p = next_token(c->p);
    return true;
  }
  return false;
}
static void expect(ExprCursor *c, const char *s) {
  if (!eat(c, s))
  fe_error(c->p ? c->p->t.loc : c->loc, "expected %s in #if", s);
}
static Val value(uint64_t x) {
  return (Val){x, false};
}
static unsigned pp_digit(unsigned char c) {
  if (c >= '0' && c <= '9')
  return c - '0';
  if (c >= 'A' && c <= 'F')
  return c - 'A' + 10;
  if (c >= 'a' && c <= 'f')
  return c - 'a' + 10;
  return 16;
}

/* Source and wide literal encoding are UTF-8/Unicode scalar values on this
 * target. Return one decoded scalar or one numeric escape code unit. */
static uint32_t literal_char(const char **at, Tok t, bool gnu, uint32_t max,
                             bool *numeric) {
  const unsigned char *s = (const unsigned char *)*at;
  uint32_t u = *s++;
  *numeric = false;
  if (u == '\\') {
    unsigned code = *s++;
    switch (code) {
      case '\'' : case '"' : case '?' : case '\\' : u = code;
      break;
      case 'a' : u = 7;
      break;
      case 'b' : u = 8;
      break;
      case 'f' : u = 12;
      break;
      case 'n' : u = 10;
      break;
      case 'r' : u = 13;
      break;
      case 't' : u = 9;
      break;
      case 'v' : u = 11;
      break;
      case 'e' : case 'E' :
      if (!gnu)
      fe_error(t.loc, "unknown escape sequence in literal");
      u = 27;
      break;
      case 'x' :
      *numeric = true;
      if (pp_digit(*s) == 16)
      fe_error(t.loc, "missing hexadecimal digits in escape");
      for (u = 0; pp_digit(*s) < 16; ++s) {
        unsigned d = pp_digit(*s);
        if (u > (max - d) / 16)
        fe_error(t.loc, "hexadecimal escape out of range");
        u = 16 * u + d;
      }
      break;
      case 'u' : case 'U' :
      u = 0;
      for (unsigned n = code == 'u' ? 4 : 8; n; --n, ++s) {
        unsigned d = pp_digit(*s);
        if (d == 16)
        fe_error(t.loc, "malformed universal character name in literal");
        u = 16 * u + d;
      }
      if (u > 0x10ffff || (u >= 0xd800 && u <= 0xdfff))
      fe_error(t.loc, "invalid universal character name in literal");
      break;
      default :
      if (code < '0' || code > '7')
      fe_error(t.loc, "unknown escape sequence in literal");
      *numeric = true;
      u = code - '0';
      for (unsigned n = 1; n < 3 && *s >= '0' && *s <= '7'; ++n, ++s)
      u = 8 * u + *s - '0';
      if (u > max)
      fe_error(t.loc, "octal escape out of range");
      break;
    }
  } else if (u >= 0x80) {
    unsigned n = u >= 0xc2 && u <= 0xdf ? 1 :
    u >= 0xe0 && u <= 0xef ? 2 :
    u >= 0xf0 && u <= 0xf4 ? 3 : 0;
    if (!n)
    fe_error(t.loc, "invalid UTF-8 in literal");
    u &= (1u << (6 - n)) - 1;
    for (unsigned i = 0; i < n; ++i, ++s) {
      if ((*s & 0xc0) != 0x80)
      fe_error(t.loc, "invalid UTF-8 in literal");
      u = (u << 6) | (*s & 63);
    }
    if ((n == 2 && u < 0x800) || (n == 3 && u < 0x10000) ||
        u > 0x10ffff || (u >= 0xd800 && u <= 0xdfff))
    fe_error(t.loc, "invalid UTF-8 in literal");
  }
  *at = (const char *)s;
  return u;
}

static unsigned utf8_bytes(uint32_t u, unsigned char buf[4]) {
  if (u < 0x80) {
    buf[0] = (unsigned char)u;
    return 1;
  }
  unsigned n = u < 0x800 ? 2 : u < 0x10000 ? 3 : 4;
  for (unsigned i = n - 1; i; --i) {
    buf[i] = 0x80 | (u & 63);
    u >>= 6;
  }
  buf[0] = (n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | u;
  return n;
}

static Val character(Tok t, const ExprCursor *c) {
  const char *q = strchr(t.text, '\'');
  unsigned pfx = (unsigned)(q - t.text);
  bool u8 = pfx == 2, u16 = pfx == 1 && *t.text == 'u',
      wide = pfx == 1 && *t.text == 'L';
  uint32_t max = !pfx || u8 ? UINT8_MAX :
  (u16 || (wide && c->short_wchar)) ? UINT16_MAX : UINT32_MAX;
  unsigned count = 0, bytes = 0;
  uint32_t result = 0;
  for (++q; *q && *q != '\''; ++count) {
    bool numeric;
    uint32_t u = literal_char(&q, t, c->gnu, max, &numeric);
    if (pfx) {
      if (count || (!numeric && ((u8 && u >= 0x80) || (max == UINT16_MAX && u > max))))
      fe_error(t.loc, "character constant is not one code unit");
      result = u;
    } else {
      unsigned char data[4];
      unsigned n = numeric ? 1 : utf8_bytes(u, data);
      if (numeric)
      data[0] = (unsigned char)u;
      for (unsigned j = 0; j < n; ++j) {
        result = (result << 8) | data[j];
        ++bytes;
      }
    }
  }
  if (!count)
  fe_error(t.loc, "empty character constant");
  /* LP64 signed-char policy. Ordinary multichar constants pack bytes into
   * a 32-bit int, keeping the final four bytes, as on common Unix hosts. */
  if (!pfx && bytes == 1)
  return value(c->unsigned_char ? result : (uint64_t)(int64_t)(int8_t)result);
  if (!pfx || (wide && !c->short_wchar))
  return value((uint64_t)(int64_t)(int32_t)result);
  return (Val){result, true};
}

static Val number(Tok t, const ExprCursor *c) {
  const char *s = t.text;
  if (t.kind == T_CHARACTER)
  return character(t, c);
  unsigned base = 10;
  if (s[0] == '0') {
    if (s[1] == 'x' || s[1] == 'X') {
      base = 16;
      s += 2;
    } else if (s[1] == 'o' || s[1] == 'O') {
      base = 8;
      fe_octal_prefix(c->options,t.loc);
      s += 2;
    } else if (s[1] == 'b' || s[1] == 'B') {
      base = 2;
      if (!c->c23 && !c->gnu)
      fe_error(t.loc, "binary integer constant requires C23");
      if (c->c23 && c->options->warn_c11_c23>0)
      fe_warn(t.loc, "binary constants are a C23 feature [-Wc11-c23-compat]");
      s += 2;
    } else
    base = 8;
  }
  uint64_t v = 0;
  bool any = false;
  for (;; ++s) {
    unsigned d = pp_digit(*s);
    if (*s == '\'') {
      if (!c->c23 || !any || pp_digit(s[1]) >= base)
      fe_error(t.loc, "invalid integer digit separator: %s", t.text);
      continue;
    }
    if (d >= base)
    break;
    if (v > (UINT64_MAX - d) / base)
    fe_error(t.loc, "integer constant exceeds uintmax_t: %s", t.text);
    v = v * base + d;
    any = true;
  }
  if (!any)
  fe_error(t.loc, "invalid integer in #if: %s", t.text);
  bool uns = *s == 'u' || *s == 'U';
  if (uns)
  ++s;
  bool bitint = !strncmp(s, "wb", 2) || !strncmp(s, "WB", 2);
  if (bitint) {
    fe_c23_extension(c->options,t.loc,"literal 'wb' suffixes");
    s += 2;
  } else if (*s == 'l' || *s == 'L') {
    char l = *s++;
    if (*s == l)
    ++s;
  }
  if (!uns && (*s == 'u' || *s == 'U')) {
    uns = true;
    ++s;
  }
  if (*s)
  fe_error(t.loc, "invalid integer suffix or digit: %s", t.text);
  if (!uns && v > INT64_MAX) {
    if (bitint || (base == 10 && !c->gnu))
    fe_error(t.loc, "signed integer constant exceeds intmax_t: %s", t.text);
    uns = true; /* Unsuffixed nondecimal constants can select uintmax_t. */
  }
  return (Val){v, uns};
}
static Val evalbin(ExprCursor *c, int min, bool live, unsigned depth);
static Val conditional(ExprCursor *c, bool live, unsigned depth);
/* Recursive-descent expression evaluation has no natural bound: every '(',
 * unary operator and right-nested '?:' adds a C stack frame. Stop with an
 * ordinary diagnostic well before the thread stack is exhausted. */
enum { PP_EXPR_MAX_DEPTH = 512 };
static bool expr_depth_ok(ExprCursor *c, unsigned depth) {
  if (depth <= PP_EXPR_MAX_DEPTH) return true;
  fe_semantic_error(c->loc, "expression nesting exceeds implementation limit");
  return false;
}
static Val comma_expression(ExprCursor *c, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  Val v = conditional(c, live, depth + 1);
  while (c->p && fe_eq(c->p->t, ",")) {
    if (live)
    fe_error(c->p->t.loc, "evaluated comma operator in #if");
    /* C99 permits comma operators in unevaluated constant-expression
       operands. C90 does not have that exception. */
    if (c->options->standard_year<1999) {
      if (c->options->pedantic_errors)
      fe_error(c->p->t.loc,"comma operator in operand of #if [-Wpedantic]");
      if (c->options->warn_pedantic)
      fe_warn(c->p->t.loc,"comma operator in operand of #if [-Wpedantic]");
    }
    c->p = next_token(c->p);
    v = conditional(c, false, depth + 1);
  }
  return v;
}
static Val conditional(ExprCursor *c, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  Val v = evalbin(c, 1, live, depth + 1);
  if (eat(c, "?")) {
    Val a = comma_expression(c, live && v.x, depth + 1);
    expect(c, ":");
    Val b = conditional(c, live && !v.x, depth + 1);
    return (Val){v.x ? a.x : b.x, a.uns || b.uns};
  }
  return v;
}
static Val unary(ExprCursor *c, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  if (eat(c, "(")) {
    Val v = comma_expression(c, live, depth + 1);
    expect(c, ")");
    return v;
  }
  if (eat(c, "!"))
  return value(!unary(c, live, depth + 1).x);
  if (eat(c, "+"))
  return unary(c, live, depth + 1);
  if (c->p && fe_eq(c->p->t, "-")) {
    SrcLoc l = c->p->t.loc;
    c->p = next_token(c->p);
    Val v = unary(c, live, depth + 1);
    if (live && !c->gnu && !v.uns && v.x == (UINT64_C(1) << 63))
    fe_error(l, "signed integer overflow in #if");
    v.x = 0 - v.x;
    return v;
  }
  if (eat(c, "~")) {
    Val v = unary(c, live, depth + 1);
    v.x = ~v.x;
    return v;
  }
  if (!c->p)
  fe_error(c->loc, "missing operand in #if");
  Tok t = c->p->t;
  c->p = next_token(c->p);
  if (t.kind == T_IDENT) {
    if (c->c23 && (fe_eq(t, "true") || fe_eq(t, "false")))
    return value(fe_eq(t, "true"));
    if (live && c->warn_undef)
    fe_warn(t.loc, "'%s' is not defined, evaluates to 0 [-Wundef]", t.text);
    return value(0);
  }
  if (t.kind != T_NUMBER && t.kind != T_CHARACTER)
  fe_error(t.loc, "unexpected %s in #if", t.text);
  return number(t, c);
}
static const char *const operators[] = {
  "||", "&&", "|", "^", "&", "==", "!=", "<", ">", "<=", ">=", "<<", ">>", "+",
  "-", "*", "/", "%"
};
static const int prec[] = {
  1, 2, 3, 4, 5, 6, 6, 7, 7, 7, 7, 8, 8, 9, 9, 10, 10, 10
};
static Val evalbin(ExprCursor *c, int min, bool live, unsigned depth) {
  if (!expr_depth_ok(c, depth)) return value(0);
  Val a = unary(c, live, depth + 1);
  while (c->p) {
    size_t op = 0;
    for (; op < sizeof prec / sizeof *prec; op++)
    if (fe_eq(c->p->t, operators[op]))
    break;
    if (op == sizeof prec / sizeof *prec || prec[op] < min)
    break;
    SrcLoc l = c->p->t.loc;
    c->p = next_token(c->p);
    Val b = evalbin(c, prec[op] + 1,
                    live && !(op == 0 && a.x) && !(op == 1 && !a.x), depth + 1);
    uint64_t x = a.x, y = b.x;
    bool u = a.uns || b.uns;
    bool lt = u ? x < y : (int64_t)x < (int64_t)y;
    bool gt = u ? x > y : (int64_t)x > (int64_t)y;
    const uint64_t sign = UINT64_C(1) << 63;
    if (live && !c->gnu) {
      bool overflow = false;
      if (op == 11 || op == 12) {
        if (y >= 64)
        fe_error(l, "invalid shift count in #if");
        overflow = op == 11 && !a.uns && x > ((uint64_t)INT64_MAX >> y);
      } else if (!u) {
        if (op == 13)
        overflow = ((x ^ (x + y)) &(y ^ (x + y)) & sign) != 0;
        else if (op == 14)
        overflow = ((x ^ y) &(x ^ (x - y)) & sign) != 0;
        else if (op == 15) {
          const uint64_t ax = x & sign ? 0 - x : x;
          const uint64_t ay = y & sign ? 0 - y : y;
          const uint64_t limit = ((x ^ y) & sign) ? sign : sign - 1;
          overflow = ay && ax > limit / ay;
        } else if (op == 16 || op == 17)
        overflow = x == sign && y == UINT64_MAX;
      }
      if (overflow)
      fe_error(l, "signed integer overflow in #if");
    }
    switch (op) {
      case 0 :
      a = value(x || y);
      break;
      case 1 :
      a = value(x && y);
      break;
      case 2 :
      a = (Val){x | y, u};
      break;
      case 3 :
      a = (Val){x ^ y, u};
      break;
      case 4 :
      a = (Val){x & y, u};
      break;
      case 5 :
      a = value(x == y);
      break;
      case 6 :
      a = value(x != y);
      break;
      case 7 :
      a = value(lt);
      break;
      case 8 :
      a = value(gt);
      break;
      case 9 :
      a = value(!gt);
      break;
      case 10 :
      a = value(!lt);
      break;
      case 11 :
      a.x = y < 64 ? x << y : 0;
      break;
      case 12 :
      a.x = y < 64 ? (a.uns ? x >> y : (uint64_t)((int64_t)x >> y)) : 0;
      break;
      case 13 :
      a = (Val){x + y, u};
      break;
      case 14 :
      a = (Val){x - y, u};
      break;
      case 15 :
      a = (Val){x * y, u};
      break;
      default :
      if (!y) {
        if (live)
        fe_error(l, "division by zero in #if");
        a = (Val){0, u};
      } else if (u)
      a = (Val){op == 16 ? x / y : x % y, true};
      else if (x == (1ULL << 63) && y == UINT64_MAX)
      a = (Val){op == 16 ? x : 0, false};
      else
      a = value(op == 16 ? (uint64_t)((int64_t)x / (int64_t)y)
                           : (uint64_t)((int64_t)x % (int64_t)y));
      break;
    }
  }
  return a;
}
static bool defined(PP *p, Tok t) {
  return lookup_tok(p, &t) || (maybe_builtin_spelling(t.text) && special(t.text));
}
typedef struct {
  Seq prefix, suffix, empty;
  size_t limit, offset;
  unsigned char *bytes;
  size_t byte_count;
  bool supported;
} EmbedArgs;
/* GNU saved preprocessing output can replace long numeric byte lists by a
 * compact base64 resource. This is a raw-token encoding, not C escapes. */
static bool decode_embed(Seq text, EmbedArgs *out, SrcLoc loc) {
  if (!text.first)
  fe_error(loc, "base64 expects at least one string literal");
  size_t length = 0;
  for (PToken *n = text.first; n; n = next_token(n)) {
    const char *s = n->t.text;
    size_t l = strlen(s);
    if (n->t.kind != T_STRING || l < 2 || s[0] != '"' || s[l - 1] != '"')
    fe_error(loc, "base64 expects ordinary string literals");
    length += l - 2;
  }
  if (length % 4)
  return false;
  unsigned char *bytes = fe_alloc(length / 4 * 3 + 1);
  size_t pos = 0, produced = 0;
  unsigned quartet[4];
  for (PToken *n = text.first; n; n = next_token(n)) {
    const char *s = n->t.text + 1;
    for (; *s != '"'; s++) {
      unsigned c = (unsigned char)*s;
      int v = c >= 'A' && c <= 'Z' ? (int)(c - 'A')
      : c >= 'a' && c <= 'z' ? (int)(c - 'a' + 26)
      : c >= '0' && c <= '9' ? (int)(c - '0' + 52)
      : c == '+' ? 62
      : c == '/' ? 63
      : c == '=' ? 64
      : -1;
      if (v < 0)
      return false;
      quartet[pos % 4] = (unsigned)v;
      pos++;
      if (pos % 4 == 0) {
        unsigned a = quartet[0], b = quartet[1], d = quartet[2], e = quartet[3];
        if (a == 64 || b == 64 || (d == 64 && e != 64) ||
            ((d == 64 || e == 64) && pos != length))
        return false;
        bytes[produced++] = (unsigned char)((a << 2) | (b >> 4));
        if (d != 64)
        bytes[produced++] = (unsigned char)((b << 4) | (d >> 2));
        if (e != 64)
        bytes[produced++] = (unsigned char)((d << 6) | e);
      }
    }
  }
  out->bytes = bytes;
  out->byte_count = produced;
  return true;
}
static EmbedArgs embed_args(PP *p, PToken *v, bool probe) {
  EmbedArgs r = {.limit = SIZE_MAX, .supported = true};
  unsigned flags = 0;
  for (; v;) {
    Tok key = v->t;
    v = next_token(v);
    if (key.kind != T_IDENT)
    fe_error(key.loc, "#embed parameter name must be an identifier");
    const char *s = key.text;
    size_t len = strlen(s);
    if (len >= 4 && !strncmp(s, "__", 2) && !strcmp(s + len - 2, "__"))
    s = fe_spell_save(s + 2, len - 4);
    bool prefixed = v && fe_eq(v->t, "::");
    if (prefixed) {
      if (!next_token(v) || next_token(v)->t.kind != T_IDENT)
      fe_error(key.loc, "invalid #embed parameter namespace");
      const char *part = next_token(v)->t.text;
      size_t m = strlen(part);
      if (m >= 4 && !strncmp(part, "__", 2) && !strcmp(part + m - 2, "__"))
      part = fe_spell_save(part + 2, m - 4);
      s = join(join(s, "::"), part);
      v = next_token(next_token(v));
    }
    unsigned flag = !strcmp(s, "prefix") ? 1
    : !strcmp(s, "suffix") ? 2
    : !strcmp(s, "if_empty") ? 4
    : !strcmp(s, "limit") ? 8
    : (!strcmp(s, "gnu::offset") || !strcmp(s, "clang::offset")) ? 16
    : !strcmp(s, "gnu::base64") ? 32
    : 0;
    if (!flag) {
      if (!probe || (!prefixed && !p->opt->gnu))
      fe_error(key.loc, "unsupported #embed parameter %s", s);
      r.supported = false;
    }
    if (flags & flag)
    fe_error(key.loc, "duplicate embed parameter %s", s);
    flags |= flag;
    if (!v || !fe_eq(v->t, "(")) {
      if (flag)
      fe_error(key.loc, "expected '(' in #embed");
      continue;
    }
    v = next_token(v);
    Seq part = {0};
    /* Keep GNU's historical parenthesis-only compatibility for fixtures
     * that depend on split braces, but require the ISO balanced grammar in
     * strict C23. The stack is sized from actual token count, not C recursion. */
    size_t cap = 16, level = 1;
    char *stack = malloc(cap);
    if (!stack)
    fe_error(key.loc,"out of memory");
    stack[0] = ')';
    for (; v; v = next_token(v)) {
      Tok t = v->t;
      char open = fe_eq(t, "(") ? ')' :
      !p->opt->gnu && fe_eq(t, "[") ? ']' :
      !p->opt->gnu && fe_eq(t, "{") ? '}' : 0;
      char close = fe_eq(t, ")") ? ')' :
      !p->opt->gnu && fe_eq(t, "]") ? ']' :
      !p->opt->gnu && fe_eq(t, "}") ? '}' : 0;
      if (open) {
        if (level == cap) {
          cap *= 2;
          char *grown = realloc(stack, cap);
          if (!grown)
          fe_error(t.loc,"out of memory");
          stack = grown;
        }
        stack[level++] = open;
      } else if (close) {
        if (close != stack[level-1])
        fe_error(t.loc, "unbalanced delimiters in #embed parameter");
        if (!--level)
        break;
      }
      put(p, &part, &t, v->hide);
    }
    free(stack);
    if (!v)
    fe_error(key.loc, "unterminated #embed parameter");
    v = next_token(v);
    if (flag == 1)
    r.prefix = part;
    else if (flag == 2)
    r.suffix = part;
    else if (flag == 4)
    r.empty = part;
    else if (flag == 8 || flag == 16) {
      int old = p->testing;
      p->testing = TEST_EMBED;
      Seq expression = expand(p, part, 0);
      p->testing = old;
      for (PToken *e = expression.first; e; e = next_token(e))
      if (fe_eq(e->t, "defined"))
      fe_error(e->t.loc, "'defined' is not permitted in embed %s", s);
      ExprCursor c = {
        expression.first, key.loc, p->opt->c23, p->opt->gnu,
        p->opt->short_wchar, p->opt->plain_char_unsigned, p->opt, false
      };
      Val n = conditional(&c, true, 0);
      if (c.p || (!n.uns && (int64_t)n.x < 0))
      fe_error(key.loc, "invalid embed %s", s);
      if (flag == 16 && n.x > LONG_MAX)
      fe_error(key.loc, "too large '%s' argument", s);
      if (n.x > SIZE_MAX)
      fe_error(key.loc, "embed %s exceeds implementation limit", s);
      if (flag == 8)
      r.limit = (size_t)n.x;
      else
      r.offset = (size_t)n.x;
    } else if (flag == 32) {
      if (!decode_embed(part, &r, key.loc)) {
        if (!probe)
        fe_error(key.loc, "invalid base64 embed data");
        r.supported = false;
      }
    }
  }
  if ((flags & 32) && (flags & (8 | 16))) {
    if (!probe)
    fe_error((SrcLoc){0}, "base64 conflicts with offset/limit");
    r.supported = false;
  }
  return r;
}
static unsigned probe_header(PP *p, Tok op, Seq args, unsigned depth) {
  bool angle = false;
  bool isembed = fe_eq(op, "__has_embed");
  PToken *v = args.first;
  SmallString spelling = {0};
  bool valid;
  /* Direct header names are opaque phase-3 tokens. Computed #embed
   * operands have already been expanded while their boundaries were found.
   * For __has_include only the computed form needs an expansion here. */
  if (isembed || (v && (v->t.kind == T_HEADER || v->t.kind == T_STRING)))
  valid = header_name(&v, &angle, &spelling);
  else {
    v = expand(p, args, depth + 1).first;
    valid = header_name(&v, &angle, &spelling);
  }
  if (!valid || (!isembed && v))
  fe_error(op.loc, "%s requires a header name", op.text);
  const char *name = ss_data(&spelling);
  unsigned result;
  if (!isembed) {
    int found = -1;
    result = resolve(p, p->include_path, name, angle,
                   fe_eq(op, "__has_include_next"), p->include_dir,
                   &found, NULL, NULL, NULL, NULL);
  } else {
    EmbedArgs r = embed_args(p, v, true);
    if (!r.supported) result = 0;
    else if (r.bytes)
    result = !angle && !strcmp(name, ".") ? (r.byte_count ? 1 : 2) : 0;
    else {
      struct stat st;
      result = resource(p, p->include_path, name, angle, NULL, &st) ?
      (r.limit && (uintmax_t)st.st_size > r.offset ? 1 : 2) : 0;
    }
  }
  ss_clear(&spelling);
  return result;
}
static bool cond(PP *p, Tok *ts, size_t n, SrcLoc loc, const char *path,
                 int idir) {
  p->invalid_if = false;
  p->testing = TEST_IF;
  p->include_path = path;
  p->include_dir = idir;
  Seq expr = expand(p, seq(p, ts, n), 0);
  p->testing = TEST_NONE;
  if (p->invalid_if)
  return false;
  /* GCC does not run _Pragma inside a conditional directive. Diagnose the
   * operator and recover without changing the state of later source lines. */
  for (PToken *n = expr.first; n; n = next_token(n))
  if (fe_eq(n->t, "_Pragma") && next_token(n) && fe_eq(next_token(n)->t, "(")) {
    fe_semantic_error(n->t.loc, "missing binary operator before token '_Pragma'");
    return false;
  }
  /* Expansion still happens on the whole expression. The diagnostic only
   * applies when evaluation reaches an identifier converted to zero. */
  ExprCursor c = {
    expr.first, loc, p->opt->c23, p->opt->gnu, p->opt->short_wchar,
    p->opt->plain_char_unsigned, p->opt, p->opt->warn_undef
  };
  Val v = conditional(&c, true, 0);
  if (c.p)
  fe_error(c.p->t.loc, "unexpected token in #if: %s", c.p->t.text);
  return v.x != 0;
}
