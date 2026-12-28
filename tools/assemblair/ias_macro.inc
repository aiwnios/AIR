/* Expansion happens before the ordinary statement encoder, so all emitted
 * instructions, relocations and section transitions use the same path.
 * Retain only macro/repeat bodies, not the overwhelmingly common .byte input.
 * Bound recursive expansion and expansion size even for zero-byte bodies. */
static void macro_statement(As *a, char *s);
static int macro_token(const char *s, const char *tok) {
  size_t n = strlen(tok);
  return !strncmp(s, tok, n) && (!s[n] || isspace((unsigned char)s[n]));
}
static char *macro_tail(char *s) {
  while (*s && !isspace((unsigned char)*s)) ++s;
  space(&s);
  return s;
}
static char *macro_trim(char *s) {
  space(&s);
  char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) *--end = 0;
  return s;
}
static int macro_active(As *a) {
  return !a->cond_depth || a->cond_active[a->cond_depth - 1];
}
/* Read comma-separated arguments, preserving commas inside strings and
 * addressing operands. Whitespace within a comma-delimited argument is retained. */
static size_t macro_args(As *a, char *p, char **args, size_t cap, bool words) {
  size_t n = 0;
  space(&p);
  while (*p) {
    if (n == cap) die(a, 1, "too many assembler macro arguments");
    char *start = p;
    unsigned level = 0;
    int quoted = 0;
    for (; *p; ++p) {
      if (quoted && *p == '\\' && p[1]) { ++p; continue; }
      if (*p == '"') quoted = !quoted;
      if (quoted) continue;
      if (*p == '(' || *p == '[' || *p == '{') ++level;
      if (*p == ')' || *p == ']' || *p == '}') { if (level) --level; }
      if (!level && (*p == ',' || (words && isspace((unsigned char)*p)))) break;
    }
    if (quoted || level) die(a, -1, "unbalanced assembler macro argument");
    int delim=*p, comma=delim==',';
    if (delim) *p++ = 0;
    args[n++] = macro_trim(start);
    if (!delim) break;
    space(&p);
    if(words&&!comma&&*p==','){++p;comma=1;space(&p);}
    if (comma && !*p) {
      if (n == cap) die(a, 1, "too many assembler macro arguments");
      args[n++] = p;
    }
  }
  return n;
}
static int macro_name_char(int c) {
  return isalnum((unsigned char)c) || c == '_';
}
/* Unknown escapes belong to an inner macro/repetition or an assembler
 * string. Leave them intact for the inner substitution pass. */
static char *macro_expand(As *a, const char *p, char **names, char **vals,
                          size_t n, uint64_t serial) {
  char serialbuf[32];
  snprintf(serialbuf, sizeof serialbuf, "%" PRIu64, serial);
  size_t len = 0;
  {
    const char *q = p;
    while (*q) {
      size_t count = 1;
      if (*q == '\\') {
        if (q[1] == '@') { count = strlen(serialbuf); q += 2; goto advance; }
        const char *end = q + 1;
        while (macro_name_char(*end)) ++end;
        for (size_t j = 0; j < n; ++j)
          if (strlen(names[j]) == (size_t)(end - q - 1) &&
              !memcmp(q + 1, names[j], (size_t)(end - q - 1))) {
            count = strlen(vals[j]); q = end;
            if(q[0]=='\\'&&q[1]=='('&&q[2]==')')q+=3;
            goto advance;
          }
      }
      ++q;
    advance:
      if (count > 1048576u - len) die(a, 1, "assembler macro line too long");
      len += count;
    }
  }
  if (a->expanded_bytes > (UINT64_C(1)<<27) - len)
    die(a, 1, "assembler expansion exceeds 128 MiB");
  a->expanded_bytes += len;
  /* Expansion buffer must survive recursive processing and longjmp. */
  char *blank=str_alloc(a,len+1), *write=blank;
  while (*p) {
    if (*p == '\\') {
      if (p[1] == '@') {
        size_t count = strlen(serialbuf); memcpy(write, serialbuf, count);
        write += count; p += 2; continue;
      }
      const char *end = p + 1;
      while (macro_name_char(*end)) ++end;
      size_t j = 0;
      for (; j < n; ++j)
        if (strlen(names[j]) == (size_t)(end - p - 1) &&
            !memcmp(p + 1, names[j], (size_t)(end - p - 1))) break;
      if (j != n) {
        size_t count = strlen(vals[j]); memcpy(write, vals[j], count);
        write += count; p = end;
        if(p[0]=='\\'&&p[1]=='('&&p[2]==')')p+=3;
        continue;
      }
    }
    *write++ = *p++;
  }
  *write=0;
  return blank;
}
static void macro_replay(As *a, Macro m, char **names, char **values,
                         size_t count) {
  if (++a->macro_depth > 64) die(a, 1, "assembler macro recursion too deep");
  uint64_t serial = a->macro_serial++;
  for (size_t i = m.first; i < m.end; ++i) {
    if (++a->expansion_steps > 1000000)
      die(a, 1, "assembler expansion exceeds one million statements");
    macro_statement(a, macro_expand(a, a->macro_lines[i], names, values, count, serial));
  }
  --a->macro_depth;
}
static const char *macro_find_name(Macro m,const char **end);
static int macro_matches(Macro m,const char *name,size_t len);
static void macro_complete(As *a, Macro m) {
  if (!macro_active(a)) return;
  if (macro_token(m.header, ".macro")) {
    const char *stop,*name=macro_find_name(m,&stop);
    if(stop==name) die(a,-1,"empty assembler macro name");
    for(size_t i=0;i<a->nmacros;++i)
      if(macro_matches(a->macros[i],name,(size_t)(stop-name)))
        die(a,-1,"assembler macro already defined");
    EXTEND(a, macros, nmacros, cmacros);
    a->macros[a->nmacros++] = m;
    return;
  }
  char *header = dupstr(a, m.header);
  char *args = macro_tail(header);
  if (macro_token(header, ".rept")) {
    uint64_t count = absolute(a, expr(a, &args));
    end(a, args);
    if (count > 1000000) die(a, 1, "assembler repeat count too large");
    for (uint64_t i = 0; i < count; ++i) macro_replay(a, m, NULL, NULL, 0);
  } else {
    char *comma = strchr(args, ',');
    if (!comma) die(a, -1, "expected .irp argument list");
    *comma++ = 0;
    char *name = macro_trim(args), *values[128];
    size_t n = macro_args(a, comma, values, 128, true);
    if (!n) { values[0] = ""; n = 1; }
    for (size_t i = 0; i < n; ++i) macro_replay(a, m, &name, &values[i], 1);
  }
}
static const char *macro_find_name(Macro m, const char **end) {
  const char *p = m.header + 6;
  while (isspace((unsigned char)*p)) ++p;
  *end = p;
  while (**end && !isspace((unsigned char)**end) && **end != ',') ++*end;
  return p;
}
static int macro_matches(Macro m, const char *name, size_t len) {
  const char *end, *start = macro_find_name(m, &end);
  return (size_t)(end - start) == len && !memcmp(start, name, len);
}
static void macro_call(As *a, Macro m, char *args) {
  const char *end, *start = macro_find_name(m, &end);
  (void)start;
  char *formals = dupstr(a, end);
  space(&formals);
  if (*formals == ',') ++formals;
  char *names[128], *values[128], *actual[128];
  size_t n = macro_args(a, formals, names, 128, true);
  size_t na = macro_args(a, args, actual, 128, true);
  if (na > n) die(a, -1, "too many arguments to assembler macro");
  for (size_t i = 0; i < n; ++i) {
    char *eq = strchr(names[i], '='), *colon = strchr(names[i], ':');
    if (eq) *eq++ = 0;
    int required = colon && !strcmp(colon, ":req");
    if (colon) {
      if (!required) die(a, 1, "unsupported assembler macro formal qualifier");
      *colon = 0;
    }
    names[i] = macro_trim(names[i]);
    if(!*names[i]) die(a,-1,"empty assembler macro formal");
    for(char *p=names[i];*p;++p)
      if(!macro_name_char(*p)) die(a,1,"unsupported assembler macro formal spelling");
    for(size_t j=0;j<i;++j)
      if(!strcmp(names[j],names[i])) die(a,-1,"duplicate assembler macro formal");
    values[i]=eq?eq:required?NULL:"";
  }
  size_t positional=0;
  bool named=false, supplied[128]={0};
  for(size_t i=0;i<na;++i){
    char *value=actual[i],*eq=strchr(value,'=');
    size_t dst=positional;
    if(eq&&eq>value){
      bool key=true;
      for(char *p=value;p<eq;++p) key &= macro_name_char(*p)!=0;
      if(key){
        *eq++=0;
        for(dst=0;dst<n&&strcmp(names[dst],value);++dst){}
        if(dst==n) die(a,-1,"unknown assembler macro keyword argument");
        named=true;value=eq;
      }
    }
    if(!named) ++positional;
    else if(value==actual[i]) die(a,-1,"positional argument after assembler macro keyword");
    if(dst>=n||supplied[dst]) die(a,-1,"duplicate or excess assembler macro argument");
    supplied[dst]=true;
    if(*value) values[dst]=value;
  }
  for(size_t i=0;i<n;++i)
    if(!values[i]) die(a,-1,"missing required assembler macro argument");
  macro_replay(a, m, names, values, n);
}
static void macro_statement(As *a, char *s) {
  s = macro_trim(s);
  if (!*s) return;
  int opener = macro_token(s, ".macro") ? 'm' :
    (macro_token(s, ".irp") || macro_token(s, ".rept")) ? 'r' : 0;
  int closer = macro_token(s, ".endm") ? 'm' : macro_token(s, ".endr") ? 'r' : 0;
  if (a->capture_depth) {
    if (closer) {
      if (a->capture_stack[a->capture_depth - 1] != closer)
        die(a, -1, "mismatched assembler macro/repeat terminator");
      if (!--a->capture_depth) {
        Macro m = a->capture; m.end = a->nmacro_lines;
        macro_complete(a, m);
        return;
      }
    }
    if (opener) {
      if (a->capture_depth == sizeof a->capture_stack)
        die(a, 1, "assembler macro/repeat nesting too deep");
      a->capture_stack[a->capture_depth++] = (char)opener;
    }
    EXTEND(a, macro_lines, nmacro_lines, cmacro_lines);
    a->macro_lines[a->nmacro_lines++] = dupstr(a, s);
    return;
  }
  if (opener) {
    a->capture = (Macro){dupstr(a, s), a->nmacro_lines, 0};
    a->capture_stack[a->capture_depth++] = (char)opener;
    return;
  }
  if (closer) die(a, -1, "unmatched assembler macro/repeat terminator");
  int ifc = macro_token(s, ".ifc"), ifnc = macro_token(s, ".ifnc");
  if (ifc || ifnc || macro_token(s, ".if")) {
    if (a->cond_depth == sizeof a->cond_active)
      die(a, 1, "assembler conditional nesting too deep");
    int parent = macro_active(a), cond = 0;
    if (parent) {
      char *arg = macro_tail(s);
      if (ifc || ifnc) {
        char *parts[2];
        if (macro_args(a, arg, parts, 2, false) != 2)
          die(a, -1, "expected two string comparison operands");
        cond = !strcmp(parts[0], parts[1]) ^ ifnc;
      } else {
        int root=layout_parse(a,&arg,1,0);
        end(a,arg);
        LayoutValue v=layout_eval(a,root,0);
        if(v.section!=-2) die(a,1,"non-absolute assembler .if operand");
        cond=v.value!=0;
      }
    }
    unsigned d = a->cond_depth++;
    a->cond_active[d] = a->cond_taken[d] = parent && cond;
    a->cond_else[d] = 0;
    return;
  }
  if (macro_token(s, ".else") || macro_token(s, ".endif")) {
    if (!a->cond_depth) die(a, -1, "unmatched assembler conditional");
    unsigned d = a->cond_depth-1;
    end(a, macro_tail(s));
    if (macro_token(s, ".endif")) --a->cond_depth;
    else {
      if (a->cond_else[d]) die(a, -1, "duplicate assembler .else");
      a->cond_else[d]=1;
      a->cond_active[d]=(!d || a->cond_active[d-1]) && !a->cond_taken[d];
    }
    return;
  }
  if(!strncmp(s,".if",3)||!strncmp(s,".elseif",7))
    die(a,1,"unsupported assembler conditional directive");
  if (!macro_active(a)) return;
  if (macro_token(s, ".purgem")) {
    char *name = macro_tail(s);
    for (size_t i = a->nmacros; i; --i)
      if (macro_matches(a->macros[i-1], name, strlen(name))) {
        memmove(a->macros+i-1, a->macros+i, (a->nmacros-i)*sizeof *a->macros);
        --a->nmacros; return;
      }
    die(a, -1, "unknown assembler macro in .purgem");
  }
  char *tail = macro_tail(s), *name_end = s;
  while (*name_end && !isspace((unsigned char)*name_end)) ++name_end;
  for (size_t i = a->nmacros; i; --i)
    if (macro_matches(a->macros[i-1], s, (size_t)(name_end-s))) {
      macro_call(a, a->macros[i-1], tail);
      return;
    }
  statement(a, s);
}
