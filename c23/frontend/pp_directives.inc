static bool contains(Strs *s, const char *name) {
  for (size_t i = 0; i < s->len; ++i)
  if (!strcmp(s->data[i], name))
  return true;
  return false;
}
typedef struct IfLevel {
  bool active, taken, outer, seen_else;
  SrcLoc l;
  struct IfLevel *prev;
} IfLevel;
static void flush(PP *p, Seq *pending, Tokens *out) {
  if (!pending->first)
  return;
  if (!p->opt->assembler_cpp) {
    ExpandSink sink = {out, SIZE_MAX};
    (void)expand_core(p,*pending,0,&sink);
    if (sink.first_quote!=SIZE_MAX) {
      size_t w = sink.first_quote;
      for (size_t i=w;i<out->len;i++) {
        Tok *t = &out->data[i];
        if (t->kind==T_PUNCT && (t->text[0] == '\'' || t->text[0] == '"')) {
          fe_semantic_error(t->loc,"missing terminating %c character",t->text[0]);
          continue;
        }
        out->data[w++] = *t;
      }
      out->len = w;
      p->bad_quote = true;
    }
    *pending = (Seq){0};
    return;
  }
  Seq v = expand(p, *pending, 0);
  bool asm_cpp = p->opt->assembler_cpp;
  bool asm_comment = false, bad_quote = false;
  for (PToken *n = v.first; n; n = next_token(n)) {
    const Tok *t = &n->t;
    if (asm_cpp&&fe_token_eq(t,"#"))asm_comment = true;
    /* Unterminated quote tokens from lex.c are always single-byte T_PUNCT. */
    if (!asm_comment && t->kind == T_PUNCT && (t->text[0] == '\'' || t->text[0] == '"')) {
      /* A lone quote here is already a separate preprocessing token. Report
         the other active literals in this batch before rejecting the output. */
      fe_semantic_error(t->loc, "missing terminating %c character", t->text[0]);
      bad_quote = true;
      continue;
    }
    *fe_append_token(out) = *t;
  }
  if (bad_quote) p->bad_quote = true;
  if (asm_cpp)
  fe_push(out,(Tok){.kind=T_NL,.text="\n"});
  *pending = (Seq){0};
}
static const char *plain(Tok *d, size_t n) {
  size_t bytes = 1;
  for (size_t j = 0; j < n; ++j)
  bytes += strlen(fe_spelling(d[j])) + 1;
  char *s = fe_spell_alloc(bytes), *w = s;
  for (size_t j = 0; j < n; ++j) {
    if (j && d[j].spaced)
    *w++ = ' ';
    size_t sz = strlen(fe_spelling(d[j]));
    memcpy(w, fe_spelling(d[j]), sz);
    w += sz;
  }
  *w = 0;
  return s;
}
static void embed(PP *p, const char *file, EmbedArgs r, Tok t, Tokens *out) {
  Seq prefix = r.prefix, suffix = r.suffix, empty = r.empty;
  size_t lim = r.limit;
  FILE *f = r.bytes ? NULL : fopen(file, "rb");
  if (r.bytes)
  lim = r.byte_count;
  if (!f && !r.bytes)
  fe_error(t.loc, "cannot open %s", file);
  if (r.offset) {
    struct stat st;
    if (stat(file, &st))
    fe_error(t.loc, "cannot inspect embed resource %s", file);
    if ((uintmax_t)st.st_size <= r.offset)
    lim = 0;
    else if (r.offset > LONG_MAX || fseek(f, (long)r.offset, SEEK_SET))
    fe_error(t.loc, "cannot seek embed resource %s", file);
  }
  size_t i = 0;
  int ch;
  while (i < lim && (ch = r.bytes ? r.bytes[i] : fgetc(f)) != EOF) {
    if (!i) {
      for (PToken *n = prefix.first; n; n = next_token(n))
      fe_push(out, n->t);
    } else
    fe_push(out, synth(t, T_PUNCT, ","));
    if (!p->byte_spellings[ch])
    p->byte_spellings[ch] = num((unsigned)ch);
    fe_push(out, synth(t, T_NUMBER, p->byte_spellings[ch]));
    i++;
  }
  if (f && ferror(f))
  fe_error(t.loc, "error reading %s", file);
  if (f)
  fclose(f);
  for (PToken *n = i ? suffix.first : empty.first; n; n = next_token(n))
  fe_push(out, n->t);
  (void)p;
}
/* Classify the directive once. The spelling is authoritative even for
 * unknown directives and numeric GNU line markers. */
typedef enum {
  DIR_UNKNOWN, DIR_IF, DIR_IFDEF, DIR_IFNDEF, DIR_ELIF, DIR_ELIFDEF,
  DIR_ELIFNDEF, DIR_ELSE, DIR_ENDIF, DIR_DEFINE, DIR_UNDEF, DIR_INCLUDE,
  DIR_INCLUDE_NEXT, DIR_IMPORT, DIR_EMBED, DIR_PRAGMA, DIR_LINE, DIR_ERROR,
  DIR_WARNING
} Directive;

static Directive directive_kind(const char *s) {
  switch (*s) {
    case 'd' : if (!strcmp(s, "define")) return DIR_DEFINE;
    break;
    case 'i' :
    if (!strcmp(s, "if")) return DIR_IF;
    if (!strcmp(s, "ifdef")) return DIR_IFDEF;
    if (!strcmp(s, "ifndef")) return DIR_IFNDEF;
    if (!strcmp(s, "include")) return DIR_INCLUDE;
    if (!strcmp(s, "include_next")) return DIR_INCLUDE_NEXT;
    if (!strcmp(s, "import")) return DIR_IMPORT;
    break;
    case 'e' :
    if (!strcmp(s, "endif")) return DIR_ENDIF;
    if (!strcmp(s, "else")) return DIR_ELSE;
    if (!strcmp(s, "elif")) return DIR_ELIF;
    if (!strcmp(s, "elifdef")) return DIR_ELIFDEF;
    if (!strcmp(s, "elifndef")) return DIR_ELIFNDEF;
    if (!strcmp(s, "embed")) return DIR_EMBED;
    if (!strcmp(s, "error")) return DIR_ERROR;
    break;
    case 'u' : if (!strcmp(s, "undef")) return DIR_UNDEF;
    break;
    case 'p' : if (!strcmp(s, "pragma")) return DIR_PRAGMA;
    break;
    case 'l' : if (!strcmp(s, "line")) return DIR_LINE;
    break;
    case 'w' : if (!strcmp(s, "warning")) return DIR_WARNING;
    break;
  }
  return DIR_UNKNOWN;
}

/* Incremental include-guard tracker updated one logical line at a time so
 * headers can be streamed via FeLexCursor without materializing a full-file
 * lex vector just for outer_guard(). */
typedef struct {
  const char *name;
  unsigned depth;
  bool closed, bad;
} GuardScan;

static inline void guard_scan_line(GuardScan *gs, const Tok *v, size_t n) {
  if (gs->bad || !n) return;
  if (gs->closed) {
    gs->bad = true;
    return;
  }
  if (!gs->name) {
    if (n == 3 && fe_eq(v[0], "#") && fe_eq(v[1], "ifndef") &&
        v[2].kind == T_IDENT) {
      gs->name = v[2].text;
      gs->depth = 1;
      return;
    }
    if (n == 5 && fe_eq(v[0], "#") && fe_eq(v[1], "if") &&
        fe_eq(v[2], "!") && fe_eq(v[3], "defined") && v[4].kind == T_IDENT) {
      gs->name = v[4].text;
      gs->depth = 1;
      return;
    }
    if (n == 7 && fe_eq(v[0], "#") && fe_eq(v[1], "if") &&
        fe_eq(v[2], "!") && fe_eq(v[3], "defined") && fe_eq(v[4], "(") &&
        v[5].kind == T_IDENT && fe_eq(v[6], ")")) {
      gs->name = v[5].text;
      gs->depth = 1;
      return;
    }
    gs->bad = true;
    return;
  }
  if (n < 2 || !fe_eq(v[0], "#")) return;
  Tok op = v[1];
  if (fe_eq(op, "if") || fe_eq(op, "ifdef") || fe_eq(op, "ifndef"))
  gs->depth++;
  else if (fe_eq(op, "endif")) {
    if (!--gs->depth) gs->closed = true;
  } else if (gs->depth == 1 && (fe_eq(op, "else") || fe_eq(op, "elif") ||
                                fe_eq(op, "elifdef") || fe_eq(op, "elifndef")))
  gs->bad = true;
}

/* Flat fast path for active non-directive lines whose only
 * macros are non-recursive simple object-like macros (e.g. SQLITE_OK, NULL,
 * SQLITE_PRIVATE) or Bloom-filter false positives. Avoids PToken allocation,
 * expansion span construction, expand(), and flush() on the vast majority of
 * macro-bearing lines in real C code. */
static bool expand_line_flat(PP *p, const Tok *d, size_t n, Tokens *out) {
  if (p->poisoned.len)
  return false;
  /* Cache per-token macro hits from the validation pass so the emission pass
   * never repeats hash-table probes on the same line. */
  Macro *hits_inline[64];
  Macro **hits = n <= 64 ? hits_inline : NULL;
  size_t out_n = 0;
  for (size_t j = 0; j < n; ++j) {
    if (hits) hits[j] = NULL;
    uint8_t k = d[j].kind;
    if (k == T_PUNCT && (d[j].text[0] == '\'' || d[j].text[0] == '"'))
    return false;
    if (k != T_IDENT) {
      out_n++;
      continue;
    }
    if (d[j].text[0] == '_' &&
        (d[j].text[1] == '_' || strcmp(d[j].text, "_Pragma") == 0))
    return false;
    Macro *m = lookup_tok(p, &d[j]);
    if (!m) {
      out_n++;
      continue;
    }
    if (m->fn || m->var || m->body_len > 8 ||
        m == p->date_macro || m == p->time_macro || m == p->timestamp_macro)
    return false;
    for (size_t b = 0; b < m->body_len; ++b) {
      const Tok *bt = &m->body[b];
      if (bt->kind == T_PUNCT &&
          (fe_token_eq(bt, "##") || bt->text[0] == '\'' || bt->text[0] == '"'))
      return false;
      if (bt->kind == T_IDENT) {
        uint32_t bh = fe_token_hash(bt);
        if (!bh)bh = fe_name_hash(bt->text);
        if ((bt->text[0] == '_' &&
             (bt->text[1] == '_' || strcmp(bt->text, "_Pragma") == 0)) ||
            macro_filter_hit(p, bh))
        return false;
      }
    }
    if (hits) hits[j] = m;
    out_n += m->body_len;
  }
  if (!out_n)
  return true;
  fe_reserve_tokens(out, out_n);
  Tok *w = out->data + out->len;
  for (size_t j = 0; j < n; ++j) {
    Macro *m = hits ? hits[j] : (d[j].kind == T_IDENT ? lookup_tok(p, &d[j]) : NULL);
    if (m) {
      for (size_t b = 0; b < m->body_len; ++b) {
        Tok t = m->body[b];
        t.loc = d[j].loc;
        fe_token_set_expansion(&t,d[j].loc.line,d[j].loc.column);
        t.system_header = d[j].system_header;
        if (b == 0) t.spaced = d[j].spaced;
        *w++ = t;
      }
      continue;
    }
    *w++ = d[j];
  }
  out->len = (size_t)(w - out->data);
  return true;
}

static Guard *guarded(PP *p, FileKey key) {
  Guard *g = p->guards[file_key_hash(key) &(GUARD_BUCKETS - 1)];
  for (; g; g = g->next)
  if (file_key_eq(g->key, key))
  break;
  return g;
}
static void process(PP *p, const char *path, const char *input, int idir,
                    Tokens *out, bool primary, bool inherit_system,
                    const FileKey *known_key, int open_fd, int64_t size_hint) {
  FileKey key = known_key ? *known_key : file_key_from_path(path);
  if (once_has(p, key)) {
#if !defined(_WIN32)
    if (open_fd >= 0) close(open_fd);
#endif
    return;
  }
  if (++p->depth > 200) {
#if !defined(_WIN32)
    if (open_fd >= 0) close(open_fd);
#endif
    fe_error((SrcLoc){path, 1, 1}, "include nesting exceeds 200 files");
  }
  dep_add(p, path);
  Guard *g = guarded(p, key);
  if (g && g->name && lookup(p, g->name)) {
#if !defined(_WIN32)
    if (open_fd >= 0) close(open_fd);
#endif
    p->depth--;
    return;
  }
  TokenPool local = {0}, *parent_pool = p->pool;
  p->pool = &local;
  FileKey parent_key = p->active_key;
  bool parent_has_key = p->has_active_key;
  size_t first_output = out->len;
  p->active_key = key;
  p->has_active_key = true;
  const char *parent_path = p->physical_path, *parent_timestamp = p->timestamp;
  bool parent_system_header = p->system_header,
      parent_primary = p->primary_source;
  p->primary_source = primary;
  p->physical_path = path;
  p->timestamp = NULL;
  p->system_header = inherit_system || (idir >= 0 && (size_t)idir >=
      p->opt->quote_dirs.len + p->opt->include_dirs.len);
  FeLexCursor cur;
  if (input) {
    fe_lex_cursor_init(&cur, path, input, p->opt->assembler_cpp, p->opt->keep_comments);
  } else {
    char *owned = p->pch ? pch_input(p,path,key,open_fd) :
    open_fd >= 0 ? fe_read_fd(open_fd, path, size_hint) : fe_read(path);
    fe_lex_cursor_take(&cur, path, owned, p->opt->assembler_cpp, p->opt->keep_comments);
  }
  /* Pre-size the PP output vector once for the primary TU so clean lines
   * lex directly into `out` without 15+ doubling realloc+page-fault cycles. */
  if (primary && cur.length >= 64) {
    size_t est = cur.length / 5 + 64;
    if (est > 2600000u) est = 2600000u;
    fe_reserve_tokens(out, est);
  }
  bool track_guard = (!g && !primary);
  GuardScan gs = {0};
  Tokens line_buf = {0};
  /* Most headers nest only a few conditionals. Reuse an inline stack
   * rather than allocating and abandoning an object at each #if. */
  IfLevel inline_levels[16], *levels = inline_levels, *condstack = NULL;
  size_t levels_len = 0,
      levels_cap = sizeof inline_levels / sizeof inline_levels[0];
  Seq pending = {0};
  unsigned parens = 0;
  const char *logical = path;
  int64_t delta = 0;
  for (;;) {
    /* An unfinished macro invocation may span conditional directives. Never
     * recycle its spans until flush has consumed their tokens. */
    if (!pending.first) {
      local.active = NULL;
      local.next = local.end = NULL;
    }
    bool active = !condstack || condstack->active;
    bool stamp_loc = (logical != path || delta || p->system_header);
    bool clean = false;
    unsigned physical = 1;
    Tok *d = NULL;
    size_t n = 0;
    /* Direct zero-copy fast path: lex active non-directive lines straight into
     * `out`. If the line turns out to be a directive or hits the macro filter,
     * move only that single line into `line_buf` and rewind `out->len`. */
    if (active && !p->opt->assembler_cpp && !p->pack && !p->x64_isa &&
        !p->poisoned.len && !p->opt->keep_comments && !pending.first && !stamp_loc) {
      size_t start = out->len;
      if (!fe_lex_next_line(&cur, out, p->macro_filter, MACRO_FILTER_WORDS - 1,
                            &clean, &physical))
      break;
      n = out->len - start;
      if (track_guard)
      guard_scan_line(&gs, out->data + start, n);
      if (clean)
      continue;
      line_buf.len = 0;
      fe_reserve_tokens(&line_buf, n);
      memcpy(line_buf.data, out->data + start, n * sizeof(Tok));
      line_buf.len = n;
      out->len = start;
      d = line_buf.data;
      if (!fe_eq(d[0], "#") && expand_line_flat(p, d, n, out))
      continue;
    } else if (!active && !p->opt->assembler_cpp) {
      /* Inactive #if/#ifdef branch: skip non-directive lines without interning
       * identifiers or constructing Tok records (~30% of sqlite3.c). */
      line_buf.len = 0;
      if (!fe_lex_skip_inactive_line(&cur, &line_buf, &physical))
      break;
      n = line_buf.len;
      d = line_buf.data;
      if (track_guard)
      guard_scan_line(&gs, d, n);
    } else {
      line_buf.len = 0;
      if (!fe_lex_next_line(&cur, &line_buf, p->macro_filter,
                            MACRO_FILTER_WORDS - 1, &clean, &physical))
      break;
      n = line_buf.len;
      d = line_buf.data;
      if (track_guard)
      guard_scan_line(&gs, d, n);
      if (stamp_loc) {
        for (size_t j = 0; j < n; ++j) {
          d[j].loc.path = logical;
          d[j].system_header = p->system_header;
          d[j].loc.line = (unsigned)((int64_t)d[j].loc.line + delta);
        }
      }
      if (active && !p->opt->assembler_cpp && !p->pack && !p->x64_isa &&
          !p->poisoned.len && !p->opt->keep_comments && !fe_eq(d[0], "#")) {
        if (pending.first && !parens && !fe_eq(d[0], "(")) {
          bool d0_may_expand = false;
          if (d[0].kind == T_IDENT) {
            uint32_t h0 = fe_token_hash(&d[0]);
            if (!h0)h0 = fe_name_hash(d[0].text);
            d0_may_expand =
                (d[0].text[0] == '_' &&
                 (d[0].text[1] == '_' || strcmp(d[0].text, "_Pragma") == 0)) ||
            macro_filter_hit(p, h0);
          }
          if (!d0_may_expand) {
            flush(p, &pending, out);
            local.active = NULL;
            local.next = local.end = NULL;
          }
        }
        if (!pending.first) {
          if (clean) {
            fe_reserve_tokens(out, n);
            memcpy(out->data + out->len, d, n * sizeof(Tok));
            out->len += n;
            continue;
          }
          if (expand_line_flat(p, d, n, out))
          continue;
        }
      }
    }
    if (!n)
    continue;
    if (!fe_eq(d[0], "#")) {
      if (active) {
        if (pending.last)
        d[0].spaced = true;
        /* Count open parentheses while the raw records are already hot in
         * the queue copy; comments end ASM delimiter tracking for this line. */
        put_array(p, &pending, d, n, &parens, p->opt->assembler_cpp);
        /* Preserve assembly statement boundaries after physical splicing.
           CPP function arguments may span more than one logical line. */
        if (p->opt->assembler_cpp&&!parens)
        flush(p,&pending,out);
      }
      continue;
    }
    /* In -C a leading comment is itself a preprocessing token, so a
       following # is not a directive. Once a directive is recognized,
       its internal comments are whitespace (including #define bodies). */
    if (p->opt->keep_comments) {
      size_t w = 1;
      bool separated = false;
      for (size_t j=1;j<n;++j) {
        if (d[j].kind==T_COMMENT) {
          separated = true;
          continue;
        }
        d[j].spaced |= separated;
        separated = false;
        d[w++] = d[j];
      }
      n = w;
    }
    if (n == 1)
    continue;
    Tok op = d[1];
    Directive kind = directive_kind(op.text);
    d += 2;
    n -= 2;
    bool initial = kind == DIR_IF || kind == DIR_IFDEF || kind == DIR_IFNDEF;
    bool alt = kind == DIR_ELIF || kind == DIR_ELIFDEF || kind == DIR_ELIFNDEF;
    bool conditional_directive =
        initial || alt || kind == DIR_ELSE || kind == DIR_ENDIF;
    /* __extension__ immediately preceding an expression directive
       suppresses the dialect warning, just as on GNU expression tokens. */
    bool embed_extension = kind == DIR_EMBED && pending.last &&
    fe_eq(pending.last->t, "__extension__");
    /* Kernel struct_group uses conditionals inside macro arguments. Retain the
     * unfinished call across these directives, collecting only active tokens.
     */
    if (!parens || (!conditional_directive && active)) {
      flush(p, &pending, out);
      parens = 0;
    }
    if (conditional_directive) {
      if (initial) {
        if (levels_len==levels_cap) {
          if (levels_cap>SIZE_MAX/2/sizeof *levels)
          fe_error(op.loc,"conditional nesting overflow");
          size_t cap = levels_cap*2;
          IfLevel *grown = malloc(cap*sizeof *grown);
          if (!grown)fe_error(op.loc,"out of memory");
          memcpy(grown,levels,levels_len*sizeof *grown);
          if (levels!=inline_levels)free(levels);
          levels = grown;
          levels_cap = cap;
        }
        condstack = &levels[levels_len++];
        *condstack = (IfLevel){.outer = active, .l = op.loc};
      } else if (!condstack) {
        fe_semantic_error(op.loc, "'#%s' without '#if'", op.text);
        continue;
      } else if (kind == DIR_ENDIF) {
        if (condstack->outer && n)
        fe_semantic_error(d[0].loc, "extra tokens at end of '#endif' directive");
        --levels_len;
        condstack = levels_len ? &levels[levels_len-1] : NULL;
        continue;
      } else if (condstack->seen_else) {
        fe_semantic_error(op.loc, "'#%s' after '#else'", op.text);
        fe_semantic_error(condstack->l, "the conditional began here");
        /* Keep the opener for its matching #endif but do not enter the
         * malformed duplicate branch, even if the previous #else was active. */
        condstack->active = false;
        continue;
      }
      if (kind == DIR_ELSE) {
        if (condstack->outer && n)
        fe_semantic_error(d[0].loc, "extra tokens at end of '#else' directive");
        condstack->active = condstack->outer && !condstack->taken;
        condstack->seen_else = true;
        continue;
      }
      bool q = false;
      if (condstack->outer && !condstack->taken) {
        if (p->poisoned.len)
        for (size_t j = 0; j < n; ++j) reject_poison(p, d[j]);
        if (kind == DIR_IF || kind == DIR_ELIF)
        q = cond(p, d, n, op.loc, path, idir);
        else {
          if (!n)
          fe_semantic_error(op.loc, "no macro name given in '#%s' directive", op.text);
          else if (d[0].kind != T_IDENT)
          fe_semantic_error(d[0].loc, "macro names must be identifiers");
          else {
            if (n > 1)
            fe_semantic_error(d[1].loc, "extra tokens at end of '#%s' directive", op.text);
            q = defined(p, d[0]);
            if (kind == DIR_IFNDEF || kind == DIR_ELIFNDEF)
            q = !q;
          }
        }
      }
      condstack->active = q;
      if (q)
      condstack->taken = true;
      continue;
    }
    if (!active)
    continue;
    bool poisoned = false;
    if (p->poisoned.len && kind != DIR_PRAGMA && kind != DIR_INCLUDE &&
        kind != DIR_INCLUDE_NEXT && kind != DIR_IMPORT && kind != DIR_EMBED &&
        kind != DIR_ERROR && kind != DIR_WARNING)
    for (size_t j = 0; j < n; ++j) poisoned |= reject_poison(p, d[j]);
    if (poisoned && (kind == DIR_DEFINE || kind == DIR_UNDEF)) continue;
    if (kind == DIR_DEFINE)
    define(p, d, n, op.loc, false);
    else if (kind == DIR_UNDEF) {
      if (n != 1 || d[0].kind != T_IDENT)
      fe_error(op.loc, "#undef expects an identifier");
      if (!check_macro_name(p, d[0]))
      continue;
      if (p->pch)pch_macro(p,d,1,true);
      remove_macro(p, d[0].text);
    } else if (kind == DIR_INCLUDE || kind == DIR_INCLUDE_NEXT ||
               kind == DIR_EMBED || kind == DIR_IMPORT) {
      bool isembed = kind == DIR_EMBED, angle = false;
      int found = -1;
      Seq raw = seq(p, d, n);
      if (isembed) {
        p->include_path = path;
        p->include_dir = idir;
        p->testing = TEST_EMBED;
      }
      PToken *cursor = raw.first;
      SmallString spelling = {0};
      bool valid = header_name(&cursor, &angle, &spelling);
      if (!valid) {
        for (PToken *e = raw.first; e; e = next_token(e)) e->source_token =
            true;
        Seq expanded = expand(p, raw, 0);
        cursor = expanded.first;
        valid = header_name(&cursor, &angle, &spelling);
      } else if (isembed && cursor) {
        Seq tail = {cursor, raw.last, 0};
        cursor = expand(p, tail, 0).first;
      }
      p->testing = TEST_NONE;
      if (!valid || (!isembed && cursor))
      fe_error(op.loc, "expected header name after macro expansion in #%s",
                 op.text);
      const char *name = ss_data(&spelling);
      bool next = kind == DIR_INCLUDE_NEXT;
      if (next && primary)
      fe_warn(op.loc, "#include_next in primary source file");
      const char *file = NULL;
      FileKey fk = {0};
      int open_fd = -1;
      int64_t size_hint = -1;
      if (isembed) resource(p, path, name, angle, &file, NULL);
      else resolve(p, path, name, angle, next, idir, &found, &file, &fk,
                   &open_fd, &size_hint);
      if (isembed) {
        if (!embed_extension) {
          if (!p->opt->c23&&p->opt->pedantic_errors)
          fe_error(op.loc,"'#embed' before C23 is a GCC extension");
          if (!p->opt->c23&&p->opt->warn_pedantic)
          fe_warn(op.loc,"'#embed' before C23 is a GCC extension");
          if (p->opt->warn_c11_c23>0)
          fe_warn(op.loc,"'#embed' is a C23 feature");
        }
        EmbedArgs ea = embed_args(p, cursor, false);
        if (ea.bytes) {
          if (angle || strcmp(name, "."))
          fe_error(op.loc,
                     "base64 requires quoted resource name of a single dot");
        } else {
          if (!file)
          fe_error(op.loc, "cannot open embed resource %s", name);
          if (file == name) file = ss_take(&spelling);
          dep_add(p, file);
        }
        embed(p, file, ea, op, out);
      } else {
        if (!file)
        fe_error(op.loc, "cannot find %s", name);
        if (file == name) file = ss_take(&spelling);
        if (!once_has(p, fk)) {
          Guard *ig = guarded(p, fk);
          if (ig && ig->name && lookup(p, ig->name)) {
#if !defined(_WIN32)
            if (open_fd >= 0) close(open_fd);
#endif
            dep_add(p, file);
          } else {
            process(p, file, NULL, found, out, false, p->system_header, &fk,
                    open_fd, size_hint);
          }
        } else {
#if !defined(_WIN32)
          if (open_fd >= 0) close(open_fd);
#endif
        }
        if (kind == DIR_IMPORT)
        once_add(p, fk);
      }
      ss_clear(&spelling);
    } else if (kind == DIR_PRAGMA) {
      Tok printed = handle_pragma(p,op,d,n,0);
      if (printed.kind==T_PRAGMA||printed.kind==T_X64_TARGET_PRAGMA)fe_push(out,printed);
    } else if (kind == DIR_ERROR)
    fe_error(op.loc, "#error %s", plain(d, n));
    else if (kind == DIR_WARNING)
    fe_warn(op.loc, "#warning %s", plain(d, n));
    else if (kind == DIR_LINE || op.kind == T_NUMBER) {
      Seq v = kind == DIR_LINE ? expand(p, seq(p, d, n), 0) : seq(p, d - 1, n + 1);
      if (!v.first || v.first->t.kind != T_NUMBER)
      fe_error(op.loc, "#line expects a line number");
      bool marker = op.kind == T_NUMBER;
      Tok line = v.first->t;
      const char *q = line.text;
      unsigned l = 0;
      for (bool any = false; *q; ++q) {
        if (*q == '\'' && !marker && p->opt->c23 && any &&
            q[1] >= '0' && q[1] <= '9')
        continue;
        if (*q < '0' || *q > '9' || l > (2147483647u - (*q - '0')) / 10u)
        fe_error(line.loc, "invalid #line number");
        l = 10 * l +(unsigned)(*q - '0');
        any = true;
      }
      if (!l && !marker)
      fe_error(op.loc, "invalid #line number: zero");
      delta = (int64_t)l -(int64_t)physical - 1;
      PToken *name = next_token(v.first);
      if (name) {
        Tok t = name->t;
        if (t.kind != T_STRING || *t.text != '"')
        fe_error(t.loc, "#line filename must be an ordinary string literal");
        size_t len = strlen(t.text);
        char *decoded = fe_spell_alloc(len), *w = decoded;
        for (const char *r = t.text + 1; *r != '"';) {
          bool numeric;
          uint32_t u = literal_char(&r, t, p->opt->gnu, UINT8_MAX, &numeric);
          if (!u)
          fe_error(t.loc, "NUL in #line filename");
          if (numeric)
          *w++ = (char)u;
          else {
            unsigned char code[4];
            unsigned count = utf8_bytes(u, code);
            memcpy(w, code, count);
            w += count;
          }
        }
        *w = 0;
        logical = decoded;
        /* Preexpanded C starts with a GNU marker naming the original
         * primary input. A #line cannot rename that persistent identity. */
        if (marker&&primary&&physical==1&&!next_token(name)&&p->opt->preprocessed_linemarkers)
        p->opt->diagnostic_main_file = decoded;
        if (!marker && next_token(name))
        fe_error(next_token(name)->t.loc, "extra tokens after #line filename");
      }
      if (marker) {
        /* A GNU linemarker's flags describe the destination, not the
         * diagnostic locations on the preprocessor line itself. A marker
         * without a filename still changes the header kind. */
        p->system_header = false;
        for (PToken *flag = name ? next_token(name) : NULL; flag; flag = next_token(flag))
        if (fe_eq(flag->t, "3")) p->system_header = true;
      }

    } else if (p->opt->assembler_cpp&&fe_eq(d[-2],"#")) {
      /* A leading GAS # comment may look like an unknown directive.
         GCC's assembler CPP preserves that line for the assembler. */
      append(p,&pending,seq(p, d-2,n+2));
      flush(p,&pending,out);
    } else
    fe_error(op.loc, "unknown preprocessing directive: %s", op.text);
  }
  flush(p, &pending, out);
  if (condstack)
  fe_error(condstack->l, "unterminated conditional directive");
  if (levels!=inline_levels)free(levels);
  /* Two expansions of the same single-line header have equal file/line
     coordinates. Preserve the inclusion boundary for textual -E output. */
  if (out->len>first_output)out->data[first_output].source_start = true;
  if (track_guard) {
    unsigned k = file_key_hash(key) &(GUARD_BUCKETS - 1);
    g = pp_lifetime_alloc(p,sizeof *g);
    g->key = key;
    g->name = (!gs.bad && gs.closed) ? gs.name : NULL;
    g->next = p->guards[k];
    p->guards[k] = g;
  }
  /* Definitions and output own their Tok records, not this cursor or buffer. */
  free(line_buf.data);
  fe_lex_cursor_free(&cur);
  p->pool = parent_pool;
  if (local.first) {
    TokenBlock *tail = local.first;
    while (tail->next)
    tail = tail->next;
    tail->next = p->free_blocks;
    p->free_blocks = local.first;
  }
  p->active_key = parent_key;
  p->has_active_key = parent_has_key;
  p->physical_path = parent_path;
  p->timestamp = parent_timestamp;
  p->system_header = parent_system_header;
  p->primary_source = parent_primary;
  p->depth--;
}
