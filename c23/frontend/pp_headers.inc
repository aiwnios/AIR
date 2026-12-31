static bool file_exists(const char *s) {
  struct stat st;
  return !stat(s, &st) && S_ISREG(st.st_mode);
}
#if !defined(_WIN32) && !defined(__wasi__)
static DirEntry *dir_cache_get(PP *p, const char *dir, size_t len) {
  uint32_t h = bytes_hash(dir, len);
  if (p->dir_cache.len * 10 >= p->dir_cache.cap * 6) {
    size_t ncap = p->dir_cache.cap ? p->dir_cache.cap * 2 : 32;
    DirEntry *ne = calloc(ncap, sizeof *ne);
    if (!ne) fe_error((SrcLoc){0}, "out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < p->dir_cache.cap; ++i) {
      if (!p->dir_cache.entries[i].state) continue;
      size_t j = (size_t)p->dir_cache.entries[i].hash & mask;
      while (ne[j].state) j = (j + 1) & mask;
      ne[j] = p->dir_cache.entries[i];
    }
    free(p->dir_cache.entries);
    p->dir_cache.entries = ne;
    p->dir_cache.cap = ncap;
  }
  size_t mask = p->dir_cache.cap - 1;
  size_t i = (size_t)h & mask;
  while (p->dir_cache.entries[i].state) {
    DirEntry *e = &p->dir_cache.entries[i];
    if (e->hash == h && e->path_len == len && !memcmp(e->path, dir, len))
    return e;
    i = (i + 1) & mask;
  }
  DirEntry *e = &p->dir_cache.entries[i];
  e->path = fe_copy(dir, len);
  e->path_len = len;
  e->hash = h;
  p->dir_cache.len++;
  DIR *d = opendir(e->path);
  if (!d) {
    e->state = (errno == ENOENT || errno == ENOTDIR) ? 2 : 3;
    return e;
  }
  e->state = 1;
  size_t slab_used = 0, slab_cap = 0;
  char *slab = NULL;
  size_t cnt = 0, offs_cap = 0;
  uint32_t *offs = NULL, *hashes = NULL;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    const char *nm = ent->d_name;
    if (nm[0] == '.' && (!nm[1] || (nm[1] == '.' && !nm[2])))
    continue;
    size_t nlen = strlen(nm);
    if (slab_used + nlen + 1 > slab_cap) {
      size_t ncap = slab_cap ? slab_cap * 2 : 1024;
      while (ncap < slab_used + nlen + 1) ncap *= 2;
      char *ns = realloc(slab, ncap);
      if (!ns) {
        closedir(d);
        fe_error((SrcLoc){0}, "out of memory");
      }
      slab = ns;
      slab_cap = ncap;
    }
    if (cnt == offs_cap) {
      size_t ncap = offs_cap ? offs_cap * 2 : 64;
      uint32_t *no = realloc(offs, ncap * sizeof *no);
      uint32_t *nh = realloc(hashes, ncap * sizeof *nh);
      if (!no || !nh) {
        closedir(d);
        fe_error((SrcLoc){0}, "out of memory");
      }
      offs = no;
      hashes = nh;
      offs_cap = ncap;
    }
    offs[cnt] = (uint32_t)slab_used;
    hashes[cnt] = bytes_hash(nm, nlen);
    memcpy(slab + slab_used, nm, nlen + 1);
    slab_used += nlen + 1;
    cnt++;
  }
  closedir(d);
  if (cnt) {
    size_t ncap = 16;
    while (ncap < cnt * 2) ncap *= 2;
    DirNameSlot *slots = calloc(ncap, sizeof *slots);
    if (!slots) fe_error((SrcLoc){0}, "out of memory");
    size_t smask = ncap - 1;
    for (size_t k = 0; k < cnt; ++k) {
      size_t j = (size_t)hashes[k] & smask;
      while (slots[j].off) j = (j + 1) & smask;
      slots[j].hash = hashes[k];
      slots[j].off = offs[k] + 1;
    }
    e->slab = slab;
    e->names = slots;
    e->names_cap = ncap;
  } else {
    free(slab);
  }
  free(offs);
  free(hashes);
  return e;
}
static bool dir_entry_has(const DirEntry *e, const char *seg, size_t len) {
  if (!e->names_cap) return false;
  uint32_t h = bytes_hash(seg, len);
  size_t mask = e->names_cap - 1;
  size_t i = (size_t)h & mask;
  while (e->names[i].off) {
    if (e->names[i].hash == h) {
      const char *nm = e->slab +(e->names[i].off - 1);
      if (!memcmp(nm, seg, len) && nm[len] == 0)
      return true;
    }
    i = (i + 1) & mask;
  }
  return false;
}
static bool dir_cache_may_exist(PP *p, const char *dir, size_t dir_len,
                                const char *name) {
  if (!name[0] || name[0] == '/') return true;
  if (!dir || !dir_len) {
    dir = ".";
    dir_len = 1;
  }
  while (dir_len > 1 && dir[dir_len - 1] == '/') --dir_len;
  char cur_stack[512];
  char *cur_heap = NULL;
  const char *cur = dir;
  size_t cur_len = dir_len;
  const char *seg = name;
  for (;;) {
    const char *sl = strchr(seg, '/');
    size_t slen = sl ? (size_t)(sl - seg) : strlen(seg);
    if (!slen || (seg[0] == '.' && (slen == 1 || (slen == 2 && seg[1] == '.')))) {
      free(cur_heap);
      return true;
    }
    DirEntry *de = dir_cache_get(p, cur, cur_len);
    if (de->state == 2) {
      free(cur_heap);
      return false;
    }
    if (de->state == 3) {
      free(cur_heap);
      return true;
    }
    if (!dir_entry_has(de, seg, slen)) {
      free(cur_heap);
      return false;
    }
    if (!sl) {
      free(cur_heap);
      return true;
    }
    bool need_slash = !(cur_len == 1 && cur[0] == '/');
    size_t next_len = cur_len +(need_slash ? 1 : 0) + slen;
    char *dst;
    if (next_len + 1 <= sizeof cur_stack) {
      dst = cur_stack;
      if (cur != cur_stack) memcpy(dst, cur, cur_len);
    } else {
      char *nh = malloc(next_len + 1);
      if (!nh) {
        free(cur_heap);
        fe_error((SrcLoc){0}, "out of memory");
      }
      memcpy(nh, cur, cur_len);
      free(cur_heap);
      cur_heap = dst = nh;
    }
    if (need_slash) dst[cur_len] = '/';
    memcpy(dst + cur_len + (need_slash ? 1 : 0), seg, slen);
    dst[next_len] = 0;
    cur = dst;
    cur_len = next_len;
    seg = sl + 1;
  }
}
static void dir_cache_free(DirCache *c) {
  for (size_t i = 0; i < c->cap; ++i) {
    if (!c->entries[i].state) continue;
    free(c->entries[i].path);
    free(c->entries[i].slab);
    free(c->entries[i].names);
  }
  free(c->entries);
  *c = (DirCache){0};
}
#endif
static void inc_cache_free(IncludeCache *c) {
  for (size_t i = 0; i < c->cap; ++i) {
    free(c->slots[i].origin);
    free(c->slots[i].name);
  }
  free(c->slots);
  *c = (IncludeCache){0};
}
static uint32_t inc_cache_hash(const char *origin, size_t olen,
                               const char *name, size_t nlen,
                               bool angle, bool next, int skip) {
  uint32_t h = bytes_hash(name, nlen);
  if (olen) h = (h * 16777619u) ^ bytes_hash(origin, olen);
  h ^= (uint32_t)(angle ? 1u : 0u) | ((uint32_t)(next ? 2u : 0u)) |
  ((uint32_t)(skip + 4) << 2);
  h ^= h >> 16;
  h *= 0x85ebca6bu;
  return h ^ (h >> 13);
}
static IncludeCacheEntry *inc_cache_lookup(const IncludeCache *c,
                                           const char *origin, size_t olen,
                                           const char *name, size_t nlen,
                                           bool angle, bool next, int skip,
                                           uint32_t h) {
  if (!c->cap) return NULL;
  size_t mask = c->cap - 1;
  size_t i = (size_t)h & mask;
  while (c->slots[i].name) {
    IncludeCacheEntry *e = &c->slots[i];
    if (e->hash == h && e->angle == angle && e->next == next && e->skip == skip &&
        !strncmp(e->name, name, nlen) && e->name[nlen] == 0 &&
        !strncmp(e->origin, origin, olen) && e->origin[olen] == 0)
    return e;
    i = (i + 1) & mask;
  }
  return NULL;
}
static void inc_cache_insert(IncludeCache *c, const char *origin, size_t olen,
                             const char *name, size_t nlen, bool angle,
                             bool next, int skip, uint32_t h, bool found,
                             const char *path, FileKey key, int found_idir) {
  if (c->len * 10 >= c->cap * 6) {
    size_t ncap = c->cap ? c->cap * 2 : 128;
    IncludeCacheEntry *ns = calloc(ncap, sizeof *ns);
    if (!ns) fe_error((SrcLoc){0}, "out of memory");
    size_t mask = ncap - 1;
    for (size_t i = 0; i < c->cap; ++i) {
      if (!c->slots[i].name) continue;
      size_t j = (size_t)c->slots[i].hash & mask;
      while (ns[j].name) j = (j + 1) & mask;
      ns[j] = c->slots[i];
    }
    free(c->slots);
    c->slots = ns;
    c->cap = ncap;
  }
  size_t mask = c->cap - 1;
  size_t i = (size_t)h & mask;
  while (c->slots[i].name) i = (i + 1) & mask;
  c->slots[i] = (IncludeCacheEntry){
    .origin = fe_copy(origin, olen),
    .name = fe_copy(name, nlen),
    .hash = h,
    .skip = skip,
    .angle = angle,
    .next = next,
    .found = found,
    .path = path,
    .key = key,
    .found_idir = found_idir,
  };
  c->len++;
}
/* Probes request only existence/metadata. An actual include or embed also
 * needs a durable path for diagnostic locations and dependency records.
 * Keep borrowed absolute/bare names; copy only a winning inline candidate
 * (a winning heap candidate transfers without another copy). */
static bool probe_path(PP *p, const char *dir, size_t n, bool slash,
                       const char *name, const char **path, struct stat *info,
                       int *out_fd) {
#if !defined(_WIN32) && !defined(__wasi__)
  if (p && !dir_cache_may_exist(p, dir, n, name))
  return false;
#else
  (void)p;
#endif
  PpScratch scratch;
  char *built = dir ? scratch_concat(&scratch, dir, n, slash, name) : NULL;
  const char *candidate = built ? built : name;
  struct stat local;
  if (!info) info = &local;
  bool hit = false;
  int fd = -1;
#if !defined(_WIN32)
  if (out_fd) {
    fd = open(candidate, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
      if (!fstat(fd, info) && S_ISREG(info->st_mode)) {
        hit = true;
      } else {
        close(fd);
        fd = -1;
      }
    } else if (errno == EACCES) {
      /* Preserve exact "Permission denied" error from fe_read() on chmod 000. */
      hit = !stat(candidate, info) && S_ISREG(info->st_mode);
    }
  } else
#endif
  {
    hit = !stat(candidate, info) && S_ISREG(info->st_mode);
  }
  if (hit) {
    if (path) *path = built ? scratch_take(&scratch, built) : name;
    else if (built) scratch_release(&scratch, built);
    if (out_fd) *out_fd = fd;
  } else {
    if (built) scratch_release(&scratch, built);
  }
  return hit;
}
static bool probe_relative(PP *p, const char *from, const char *name,
                           const char **path, struct stat *info, int *out_fd) {
  const char *slash = strrchr(from, '/');
  return probe_path(p, slash ? from : NULL,
                    slash ? (size_t)(slash - from) + 1 : 0,
                    false, name, path, info, out_fd);
}
enum { INCLUDE_SOURCE_DIR = -1, INCLUDE_NO_ORIGIN = -2 };
static bool resolve(PP *p, const char *from, const char *name, bool angle,
                    bool next, int skip, int *found, const char **path,
                    FileKey *key_out, int *fd_out, int64_t *size_out) {
  if (fd_out) *fd_out = -1;
  if (size_out) *size_out = -1;
  /* A primary source or an absolute-path header has no search-list origin
     to resume. Match the ordinary quote/angle lookup in that case, without
     changing the existing behavior for headers found relative to a file. */
  if (skip == INCLUDE_NO_ORIGIN)
  next = false;
  const char *origin = "";
  size_t olen = 0;
  if (name[0] != '/' && !angle && !next) {
    const char *sl = strrchr(from, '/');
    if (sl) {
      origin = from;
      olen = (size_t)(sl - from) + 1;
    }
  }
  int key_skip = next ? skip : INCLUDE_NO_ORIGIN;
  bool key_angle = (name[0] == '/') ? true : angle;
  size_t nlen = strlen(name);
  uint32_t chash = inc_cache_hash(origin, olen, name, nlen, key_angle, next, key_skip);
  IncludeCacheEntry *ce = inc_cache_lookup(&p->inc_cache, origin, olen,
                                           name, nlen, key_angle, next,
                                           key_skip, chash);
  if (ce) {
    if (!ce->found) return false;
    *found = ce->found_idir;
    if (path) *path = ce->path;
    if (key_out) *key_out = ce->key;
    return true;
  }
  struct stat st;
  const char *resolved = NULL;
  int found_idir = INCLUDE_NO_ORIGIN;
  bool hit = false;
  if (name[0] == '/') {
    hit = probe_path(p, NULL, 0, false, name, &resolved, &st, fd_out);
    found_idir = INCLUDE_NO_ORIGIN;
  } else {
    if (!angle && !next && probe_relative(p, from, name, &resolved, &st, fd_out)) {
      found_idir = INCLUDE_SOURCE_DIR;
      hit = true;
    } else {
      const size_t quote = p->opt->quote_dirs.len;
      const size_t ordinary = quote + p->opt->include_dirs.len;
      /* include_next resumes the chain that supplied the parent, including quote
         directories if it came from one. Bracketed first lookups start at -I. */
      for (size_t i = next ? (size_t)(skip + 1) : angle ? quote : 0;
           i < ordinary + p->opt->system_dirs.len; ++i) {
        const char *dir = i < quote ? p->opt->quote_dirs.data[i]
        : i < ordinary ? p->opt->include_dirs.data[i - quote]
        : p->opt->system_dirs.data[i - ordinary];
        if (probe_path(p, dir, strlen(dir), true, name, &resolved, &st, fd_out)) {
          found_idir = (int)i;
          hit = true;
          break;
        }
      }
    }
  }
  if (!hit) {
    inc_cache_insert(&p->inc_cache, origin, olen, name, nlen, key_angle, next,
                     key_skip, chash, false, NULL, (FileKey){0}, INCLUDE_NO_ORIGIN);
    return false;
  }
  if (resolved == name)
  resolved = fe_spell_save(name, nlen);
  FileKey fk = file_key_from_stat(&st);
  inc_cache_insert(&p->inc_cache, origin, olen, name, nlen, key_angle, next,
                   key_skip, chash, true, resolved, fk, found_idir);
  *found = found_idir;
  if (path) *path = resolved;
  if (key_out) *key_out = fk;
  if (size_out && st.st_size >= 0) *size_out = (int64_t)st.st_size;
  return true;
}
/* Binary resources use --embed-dir, not C header search directories. */
static bool resource(PP *p, const char *from, const char *name, bool angle,
                     const char **path, struct stat *info) {
  if (p->pch)fe_error((SrcLoc){from,1,1},"embed resources/probes are not supported in AIR PCH prefix");
  if (name[0] == '/')
  return probe_path(p, NULL, 0, false, name, path, info, NULL);
  if (!angle && probe_relative(p, from, name, path, info, NULL))
  return true;
  for (size_t i = 0; i < p->opt->embed_dirs.len; i++) {
    const char *dir = p->opt->embed_dirs.data[i];
    if (probe_path(p, dir, strlen(dir), true, name, path, info, NULL))
    return true;
  }
  return false;
}
/* The header spelling is owned until lookup completes, not until TU end.
 * Most names fit in SmallString; only resolved physical paths may escape. */
static bool header_name(PToken **cursor, bool *angle, SmallString *name) {
  PToken *n = *cursor;
  if (!n) return false;
  const char *s = n->t.text;
  size_t len = strlen(s);
  if (n->t.kind == T_HEADER ||
      (n->t.kind == T_STRING && len > 2 && s[0] == '"' && s[len - 1] == '"')) {
    *angle = *s == '<';
    *cursor = next_token(n);
    ss_append(name, s + 1, len - 2);
    return true;
  }
  if (!fe_eq(n->t, "<")) return false;
  *angle = true;
  size_t k = 0;
  PToken *e = next_token(n);
  for (; e && !fe_eq(e->t, ">"); e = next_token(e))
  k = string_sum(k, strlen(fe_spelling(e->t)));
  if (!e || !k) return false;
  char *w = ss_resize(name, k);
  for (n = next_token(n); n != e; n = next_token(n)) {
    const char *part = fe_spelling(n->t);
    size_t m = strlen(part);
    memcpy(w, part, m);
    w += m;
  }
  *cursor = next_token(e);
  return true;
}
