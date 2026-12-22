/* Canonical decomposition, ordering, and composition for C23 identifiers.
   No locale, Unicode runtime library, or tables from another compiler. */
typedef struct {
  uint32_t a, b, c;
} UEntry;
#include "lex_nfc_data.inc"
#define UCOUNT(a) (sizeof(a) / sizeof((a)[0]))
static unsigned canonical_class(uint32_t c) {
  size_t lo = 0, hi = UCOUNT(ccc);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (c < ccc[m].a)
      hi = m;
    else if (c > ccc[m].b)
      lo = m + 1;
    else
      return ccc[m].c;
  }
  return 0;
}
typedef struct {
  uint32_t *p;
  size_t n, cap;
} Codepoints;
static void cp_append(Codepoints *v, uint32_t u) {
  if (v->n == v->cap) {
    v->cap = v->cap ? 2 * v->cap : 16;
    v->p = realloc(v->p, v->cap * sizeof(*v->p));
    if (!v->p)
      abort();
  }
  v->p[v->n++] = u;
}
static void decompose_to(Codepoints *v, uint32_t c) {
  /* Hangul decomposition/composition is algorithmic in the Unicode Standard. */
  if (c >= 0xac00 && c < 0xac00 + 11172) {
    unsigned s = c - 0xac00;
    cp_append(v, 0x1100 + s / 588);
    cp_append(v, 0x1161 + (s % 588) / 28);
    if (s % 28)
      cp_append(v, 0x11a7 + s % 28);
    return;
  }
  size_t lo = 0, hi = UCOUNT(decomps);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (c < decomps[m].a)
      hi = m;
    else if (c > decomps[m].a)
      lo = m + 1;
    else {
      decompose_to(v, decomps[m].b);
      if (decomps[m].c)
        decompose_to(v, decomps[m].c);
      return;
    }
  }
  cp_append(v, c);
}
static uint32_t compose_pair(uint32_t a, uint32_t b) {
  if (a >= 0x1100 && a < 0x1100 + 19 && b >= 0x1161 && b < 0x1161 + 21)
    return 0xac00 + (a - 0x1100) * 588 + (b - 0x1161) * 28;
  if (a >= 0xac00 && a < 0xac00 + 11172 && !((a - 0xac00) % 28) && b > 0x11a7 &&
      b < 0x11a7 + 28)
    return a + (b - 0x11a7);
  size_t lo = 0, hi = UCOUNT(comps);
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    UEntry e = comps[m];
    if (a < e.a || (a == e.a && b < e.b))
      hi = m;
    else if (a > e.a || b > e.b)
      lo = m + 1;
    else
      return e.c;
  }
  return 0;
}
static bool nfc(const Codepoints *original) {
  Codepoints v = {0};
  for (size_t i = 0; i < original->n; i++)
    decompose_to(&v, original->p[i]);
  /* Stable counting sort only disordered runs of nonstarters. A very long
     identifier with alternating combining classes still costs linear passes. */
  for (size_t i = 0; i < v.n;) {
    if (!canonical_class(v.p[i])) {
      ++i;
      continue;
    }
    size_t j = i;
    unsigned prev = 0;
    bool disorder = false;
    while (j < v.n) {
      unsigned cl = canonical_class(v.p[j]);
      if (!cl)
        break;
      if (prev > cl)
        disorder = true;
      prev = cl;
      ++j;
    }
    if (disorder) {
      size_t offsets[256] = {0};
      for (size_t k = i; k < j; k++)
        ++offsets[canonical_class(v.p[k])];
      size_t acc = 0;
      for (size_t k = 0; k < 256; k++) {
        size_t n = offsets[k];
        offsets[k] = acc;
        acc += n;
      }
      uint32_t *tmp = malloc((j - i) * sizeof(*tmp));
      if (!tmp)
        abort();
      for (size_t k = i; k < j; k++)
        tmp[offsets[canonical_class(v.p[k])]++] = v.p[k];
      memcpy(v.p + i, tmp, (j - i) * sizeof(*tmp));
      free(tmp);
    }
    i = j;
  }
  size_t out = 0, starter = SIZE_MAX;
  unsigned prev = 0;
  for (size_t k = 0; k < v.n; k++) {
    uint32_t c = v.p[k], composite = 0;
    unsigned cl = canonical_class(c);
    if (starter != SIZE_MAX && (!prev || prev < cl))
      composite = compose_pair(v.p[starter], c);
    if (composite)
      v.p[starter] = composite;
    else {
      if (!cl)
        starter = out;
      v.p[out++] = c;
      prev = cl;
    }
  }
  bool ok = out == original->n && !memcmp(v.p, original->p, out * sizeof(*v.p));
  free(v.p);
  return ok;
}
static unsigned encode_utf8(char *out, uint32_t u) {
  if (u < 0x80) {
    out[0] = (char)u;
    return 1;
  }
  if (u < 0x800) {
    out[0] = (char)(0xc0 | (u >> 6));
    out[1] = (char)(0x80 | (u & 63));
    return 2;
  }
  if (u < 0x10000) {
    out[0] = (char)(0xe0 | (u >> 12));
    out[1] = (char)(0x80 | ((u >> 6) & 63));
    out[2] = (char)(0x80 | (u & 63));
    return 3;
  }
  out[0] = (char)(0xf0 | (u >> 18));
  out[1] = (char)(0x80 | ((u >> 12) & 63));
  out[2] = (char)(0x80 | ((u >> 6) & 63));
  out[3] = (char)(0x80 | (u & 63));
  return 4;
}
/* Called only for identifiers containing non-ASCII bytes or a UCN.
   Derive semantic UTF-8 once and retain the original spelling for #. */
static void validate_name(Tok *t, const char *raw, size_t len) {
  const char *p = raw, *end = raw + len;
  size_t decoded_len = len;
  bool escaped = false;
  Codepoints cp = {0};
  while (p<end) {
    uint32_t u;
    unsigned n;
    if (*p == '\\') {
      n = p[1] == 'u' ? 6 : 10;
      u = 0;
      for (unsigned i = 2; i < n; i++)
        u = (u << 4) | (unsigned)hexval(p[i]);
      /* The escape occupies 6 or 10 source bytes, at least as many
         as the 1..4 UTF-8 bytes for its scalar. */
      decoded_len -= n - (u<0x80?1:u<0x800?2:u<0x10000?3:4);
      escaped = true;
    } else if ((unsigned char)*p >= 128)
      n = decode(p, &u);
    else {
      n = 1;
      u = (unsigned char)*p;
    }
    cp_append(&cp, u);
    p += n;
  }
  if (!nfc(&cp))
    fe_error(t->loc, "identifier is not in Unicode normalization form NFC");
  if (escaped) {
    if (len>SIZE_MAX-2 || decoded_len>SIZE_MAX-2-len)
      fe_error(t->loc, "token too large");
    char *word = fe_alloc(decoded_len+len+2), *w = word;
    for (size_t i = 0; i < cp.n; i++) {
      w += encode_utf8(w, cp.p[i]);
    }
    *w++ = 0;
    memcpy(w,raw,len);
    w[len]=0;
    t->has_spelling = true;
    t->text = word;
  }
  free(cp.p);
}
