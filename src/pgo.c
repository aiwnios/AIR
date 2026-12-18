#include "air/pgo.h"
#include "air/block_ir.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <process.h>
#  include <windows.h>
#  define air_pgo_getpid() ((unsigned long)_getpid())
#else
#  include <unistd.h>
#  define air_pgo_getpid() ((unsigned long)getpid())
#endif

static const unsigned char AIR_PGO_FILE_MAGIC[AIR_PGO_MAGIC_LEN] = {
    'A', 'I', 'P', 'G', 'O', '0', '0', '1'};

/* ---- Locking & serialization helpers ---- */

static void pgo_lock(uint32_t *lock) {
  while (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
  }
}

static void pgo_unlock(uint32_t *lock) {
  __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
  return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

static void put_le16(unsigned char *p, uint16_t v) {
  p[0] = (unsigned char)(v & 0xffu);
  p[1] = (unsigned char)((v >> 8) & 0xffu);
}

static void put_le32(unsigned char *p, uint32_t v) {
  p[0] = (unsigned char)(v & 0xffu);
  p[1] = (unsigned char)((v >> 8) & 0xffu);
  p[2] = (unsigned char)((v >> 16) & 0xffu);
  p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static void put_le64(unsigned char *p, uint64_t v) {
  for (unsigned i = 0; i < 8; i++)
    p[i] = (unsigned char)((v >> (i * 8u)) & 0xffu);
}

static uint16_t get_le16(const unsigned char *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const unsigned char *p) {
  uint64_t v = 0;
  for (unsigned i = 0; i < 8; i++)
    v |= ((uint64_t)p[i] << (i * 8u));
  return v;
}

static uint64_t fnv1a_bytes(const void *data, size_t len, uint64_t seed) {
  const unsigned char *p = (const unsigned char *)data;
  uint64_t h = seed;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= UINT64_C(1099511628211);
  }
  return h;
}

static uint64_t pgo_entry_key_hash(const char *name, unsigned nblocks) {
  uint64_t h = fnv1a_bytes(name, strlen(name), UINT64_C(14695981039346656037));
  unsigned char nb_le[4];
  put_le32(nb_le, (uint32_t)nblocks);
  return fnv1a_bytes(nb_le, sizeof nb_le, h);
}

/* ---- Profile container ---- */

static void pgo_entries_free(AirPgoEntry *entries, unsigned count) {
  if (!entries) return;
  for (unsigned i = 0; i < count; i++) {
    free(entries[i].name);
    free(entries[i].counts);
    free(entries[i].branch_prob);
  }
  free(entries);
}

void air_pgo_profile_init(AirPgoProfile *prof) {
  if (!prof) return;
  memset(prof, 0, sizeof *prof);
}

void air_pgo_profile_free(AirPgoProfile *prof) {
  if (!prof) return;
  pgo_entries_free(prof->entries, prof->count);
  free(prof->ht);
  memset(prof, 0, sizeof *prof);
}

static int pgo_ht_rehash(AirPgoProfile *prof, unsigned min_cap) {
  unsigned cap = prof->ht_cap ? prof->ht_cap : 32u;
  while (cap < min_cap) {
    if (cap > UINT_MAX / 2u) return 0;
    cap <<= 1;
  }
  unsigned *ht = (unsigned *)calloc(cap, sizeof *ht);
  if (!ht) return 0;
  unsigned mask = cap - 1u;
  for (unsigned i = 0; i < prof->count; i++) {
    const AirPgoEntry *e = &prof->entries[i];
    unsigned slot = (unsigned)pgo_entry_key_hash(e->name, e->nblocks) & mask;
    while (ht[slot] != 0)
      slot = (slot + 1u) & mask;
    ht[slot] = i + 1u;
  }
  free(prof->ht);
  prof->ht = ht;
  prof->ht_cap = cap;
  return 1;
}

static int pgo_find_index_unlocked(const AirPgoProfile *prof, const char *name,
                                   uint64_t cfg_hash, unsigned nblocks,
                                   int exact_hash) {
  if (!prof->count || !prof->ht || !prof->ht_cap) return -1;
  unsigned mask = prof->ht_cap - 1u;
  unsigned slot = (unsigned)pgo_entry_key_hash(name, nblocks) & mask;
  int fallback = -1;
  while (prof->ht[slot] != 0) {
    unsigned idx = prof->ht[slot] - 1u;
    const AirPgoEntry *e = &prof->entries[idx];
    if (e->nblocks == nblocks && strcmp(e->name, name) == 0) {
      if (e->cfg_hash == cfg_hash) return (int)idx;
      if (!exact_hash && fallback < 0) fallback = (int)idx;
    }
    slot = (slot + 1u) & mask;
  }
  return exact_hash ? -1 : fallback;
}

static int pgo_add_unlocked(AirPgoProfile *prof, const char *name,
                            uint64_t cfg_hash, const uint64_t *counts,
                            unsigned nblocks, const uint16_t *branch_prob) {
  size_t nlen = strlen(name);
  if (!nlen || nlen > 65535u || !nblocks || nblocks > AIR_MAX_BLOCKS || !counts)
    return 0;

  uint64_t sum = 0;
  for (unsigned i = 0; i < nblocks; i++)
    sum = sat_add_u64(sum, counts[i]);

  int idx = pgo_find_index_unlocked(prof, name, cfg_hash, nblocks, 1);
  if (idx >= 0) {
    AirPgoEntry *dst = &prof->entries[idx];
    for (unsigned i = 0; i < nblocks; i++)
      dst->counts[i] = sat_add_u64(dst->counts[i], counts[i]);
    if (branch_prob) {
      if (!dst->branch_prob)
        dst->branch_prob = (uint16_t *)malloc((size_t)nblocks * sizeof *dst->branch_prob);
      if (dst->branch_prob)
        memcpy(dst->branch_prob, branch_prob, (size_t)nblocks * sizeof *dst->branch_prob);
    }
    prof->total_execs = sat_add_u64(prof->total_execs, sum);
    return 1;
  }

  if (prof->count == prof->cap) {
    unsigned ncap = prof->cap ? prof->cap * 2u : 16u;
    if (ncap <= prof->cap) return 0;
    AirPgoEntry *grown = (AirPgoEntry *)realloc(
        prof->entries, (size_t)ncap * sizeof *grown);
    if (!grown) return 0;
    prof->entries = grown;
    prof->cap = ncap;
  }

  if (!prof->ht || (prof->count + 1u) * 2u >= prof->ht_cap) {
    unsigned want = prof->ht_cap ? prof->ht_cap * 2u : 32u;
    if (!pgo_ht_rehash(prof, want)) return 0;
  }

  char *ncopy = (char *)malloc(nlen + 1u);
  uint64_t *ccopy = (uint64_t *)malloc((size_t)nblocks * sizeof *ccopy);
  uint16_t *bcopy = NULL;
  if (branch_prob)
    bcopy = (uint16_t *)malloc((size_t)nblocks * sizeof *bcopy);
  if (!ncopy || !ccopy || (branch_prob && !bcopy)) {
    free(ncopy);
    free(ccopy);
    free(bcopy);
    return 0;
  }
  memcpy(ncopy, name, nlen + 1u);
  memcpy(ccopy, counts, (size_t)nblocks * sizeof *ccopy);
  if (bcopy)
    memcpy(bcopy, branch_prob, (size_t)nblocks * sizeof *bcopy);

  unsigned new_idx = prof->count++;
  prof->entries[new_idx] = (AirPgoEntry){
      .name = ncopy,
      .cfg_hash = cfg_hash,
      .nblocks = nblocks,
      .counts = ccopy,
      .branch_prob = bcopy,
  };
  unsigned mask = prof->ht_cap - 1u;
  unsigned slot = (unsigned)pgo_entry_key_hash(ncopy, nblocks) & mask;
  while (prof->ht[slot] != 0)
    slot = (slot + 1u) & mask;
  prof->ht[slot] = new_idx + 1u;
  prof->total_execs = sat_add_u64(prof->total_execs, sum);
  return 1;
}

int air_pgo_profile_add_ex(AirPgoProfile *prof, const char *name,
                           uint64_t cfg_hash, const uint64_t *counts,
                           unsigned nblocks, const uint16_t *branch_prob) {
  if (!prof || !name || !*name || !counts || !nblocks) return 0;
  pgo_lock(&prof->lock);
  int ok = pgo_add_unlocked(prof, name, cfg_hash, counts, nblocks, branch_prob);
  pgo_unlock(&prof->lock);
  return ok;
}

int air_pgo_profile_add(AirPgoProfile *prof, const char *name,
                        const uint64_t *counts, unsigned nblocks) {
  return air_pgo_profile_add_ex(prof, name, 0, counts, nblocks, NULL);
}

int air_pgo_profile_find_ex(const AirPgoProfile *prof, const char *name,
                            uint64_t cfg_hash, unsigned nblocks,
                            uint64_t *counts_out, uint16_t *branch_prob_out,
                            int *has_branch_prob_out) {
  if (has_branch_prob_out) *has_branch_prob_out = 0;
  if (!prof || !name || !*name || !nblocks) return 0;
  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  int idx = pgo_find_index_unlocked(prof, name, cfg_hash, nblocks, cfg_hash != 0);
  int found = 0;
  if (idx >= 0) {
    const AirPgoEntry *e = &prof->entries[idx];
    if (counts_out)
      memcpy(counts_out, e->counts, (size_t)nblocks * sizeof *counts_out);
    if (has_branch_prob_out)
      *has_branch_prob_out = (e->branch_prob != NULL);
    if (branch_prob_out) {
      if (e->branch_prob) {
        memcpy(branch_prob_out, e->branch_prob,
               (size_t)nblocks * sizeof *branch_prob_out);
      } else {
        for (unsigned i = 0; i < nblocks; i++)
          branch_prob_out[i] = AIR_PGO_PROB_NEUTRAL;
      }
    }
    found = 1;
  }
  pgo_unlock(&mprof->lock);
  return found;
}

int air_pgo_profile_find(const AirPgoProfile *prof, const char *name,
                         unsigned nblocks, uint64_t *counts_out) {
  return air_pgo_profile_find_ex(prof, name, 0, nblocks, counts_out, NULL, NULL);
}

static int pgo_load_into_unlocked(AirPgoProfile *dst, const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return 0;

  unsigned char hdr[24];
  if (fread(hdr, 1, sizeof hdr, fp) != sizeof hdr ||
      memcmp(hdr, AIR_PGO_FILE_MAGIC, AIR_PGO_MAGIC_LEN) != 0 ||
      get_le32(hdr + 8) != AIR_PGO_VERSION) {
    fclose(fp);
    return 0;
  }
  uint32_t nfuncs = get_le32(hdr + 12);
  uint64_t total_execs = get_le64(hdr + 16);

  for (uint32_t i = 0; i < nfuncs; i++) {
    unsigned char rh[16];
    if (fread(rh, 1, sizeof rh, fp) != sizeof rh) goto fail;
    uint64_t cfg_hash = get_le64(rh + 0);
    uint32_t nb = get_le32(rh + 8);
    uint16_t nlen = get_le16(rh + 12);
    if (!nb || !nlen || nb > AIR_MAX_BLOCKS) goto fail;

    char *name = (char *)malloc((size_t)nlen + 1u);
    uint64_t *raw = (uint64_t *)malloc((size_t)nb * sizeof *raw);
    uint16_t *bp = (uint16_t *)malloc((size_t)nb * sizeof *bp);
    if (!name || !raw || !bp) {
      free(name);
      free(raw);
      free(bp);
      goto fail;
    }
    if (fread(name, 1, nlen, fp) != nlen || memchr(name, '\0', nlen) != NULL) {
      free(name);
      free(raw);
      free(bp);
      goto fail;
    }
    name[nlen] = '\0';

    for (uint32_t k = 0; k < nb; k++) {
      unsigned char b8[8];
      if (fread(b8, 1, sizeof b8, fp) != sizeof b8) {
        free(name);
        free(raw);
        free(bp);
        goto fail;
      }
      raw[k] = get_le64(b8);
    }
    for (uint32_t k = 0; k < nb; k++) {
      unsigned char b2[2];
      if (fread(b2, 1, sizeof b2, fp) != sizeof b2) {
        free(name);
        free(raw);
        free(bp);
        goto fail;
      }
      bp[k] = get_le16(b2);
    }

    int ok = pgo_add_unlocked(dst, name, cfg_hash, raw, nb, bp);
    free(name);
    free(raw);
    free(bp);
    if (!ok) goto fail;
  }

  /* Preserve the header's cumulative total_execs (which may reflect functions
   * truncated only at saturation, or match sum of records). */
  if (total_execs > dst->total_execs)
    dst->total_execs = total_execs;
  fclose(fp);
  return 1;

fail:
  fclose(fp);
  return 0;
}

int air_pgo_profile_load(AirPgoProfile *prof, const char *path) {
  if (!prof || !path || !*path) return 0;
  AirPgoProfile tmp;
  air_pgo_profile_init(&tmp);
  if (!pgo_load_into_unlocked(&tmp, path)) {
    air_pgo_profile_free(&tmp);
    return 0;
  }
  pgo_lock(&prof->lock);
  pgo_entries_free(prof->entries, prof->count);
  free(prof->ht);
  prof->entries = tmp.entries;
  prof->count = tmp.count;
  prof->cap = tmp.cap;
  prof->total_execs = tmp.total_execs;
  prof->ht = tmp.ht;
  prof->ht_cap = tmp.ht_cap;
  pgo_unlock(&prof->lock);
  return 1;
}

static int pgo_entry_cmp(const void *a, const void *b) {
  const AirPgoEntry *x = (const AirPgoEntry *)a;
  const AirPgoEntry *y = (const AirPgoEntry *)b;
  int c = strcmp(x->name, y->name);
  if (c != 0) return c;
  if (x->cfg_hash < y->cfg_hash) return -1;
  if (x->cfg_hash > y->cfg_hash) return 1;
  if (x->nblocks < y->nblocks) return -1;
  if (x->nblocks > y->nblocks) return 1;
  return 0;
}

/* Serialize concurrent in-process merge-save calls so two threads flushing to
 * the same path never lose updates between load and atomic rename. */
static uint32_t g_pgo_save_lock = 0;
static uint32_t g_pgo_tmp_seq = 0;

static int pgo_write_atomic(const AirPgoProfile *st, const char *path) {
  uint32_t seq = __atomic_fetch_add(&g_pgo_tmp_seq, 1u, __ATOMIC_RELAXED);
  size_t tlen = strlen(path) + 48u;
  char *tmp = (char *)malloc(tlen);
  if (!tmp) return 0;
  snprintf(tmp, tlen, "%s.tmp.%lu.%u", path, air_pgo_getpid(), (unsigned)seq);

  FILE *fp = fopen(tmp, "wb");
  if (!fp) {
    free(tmp);
    return 0;
  }

  unsigned char hdr[24];
  memcpy(hdr, AIR_PGO_FILE_MAGIC, AIR_PGO_MAGIC_LEN);
  put_le32(hdr + 8, AIR_PGO_VERSION);
  put_le32(hdr + 12, st->count);
  put_le64(hdr + 16, st->total_execs);
  if (fwrite(hdr, 1, sizeof hdr, fp) != sizeof hdr) goto fail;

  for (unsigned i = 0; i < st->count; i++) {
    const AirPgoEntry *fn = &st->entries[i];
    uint16_t nlen = (uint16_t)strlen(fn->name);
    unsigned char rh[16];
    put_le64(rh + 0, fn->cfg_hash);
    put_le32(rh + 8, fn->nblocks);
    put_le16(rh + 12, nlen);
    put_le16(rh + 14, 0);
    if (fwrite(rh, 1, sizeof rh, fp) != sizeof rh ||
        fwrite(fn->name, 1, nlen, fp) != nlen)
      goto fail;
    for (unsigned k = 0; k < fn->nblocks; k++) {
      unsigned char b8[8];
      put_le64(b8, fn->counts[k]);
      if (fwrite(b8, 1, sizeof b8, fp) != sizeof b8) goto fail;
    }
    for (unsigned k = 0; k < fn->nblocks; k++) {
      unsigned char b2[2];
      uint16_t prob = fn->branch_prob ? fn->branch_prob[k] : AIR_PGO_PROB_NEUTRAL;
      put_le16(b2, prob);
      if (fwrite(b2, 1, sizeof b2, fp) != sizeof b2) goto fail;
    }
  }

  if (fflush(fp) != 0 || fclose(fp) != 0) {
    remove(tmp);
    free(tmp);
    return 0;
  }

#if defined(_WIN32) || defined(_WIN64)
  /* MoveFileExA atomically replaces an existing destination on Windows without
   * a non-atomic remove()+rename() window. */
  if (!MoveFileExA(tmp, path,
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    remove(tmp);
    free(tmp);
    return 0;
  }
#else
  if (rename(tmp, path) != 0) {
    remove(tmp);
    free(tmp);
    return 0;
  }
#endif
  free(tmp);
  return 1;

fail:
  fclose(fp);
  remove(tmp);
  free(tmp);
  return 0;
}

int air_pgo_profile_merge_save(const AirPgoProfile *prof, const char *path) {
  if (!prof || !path || !*path) return 0;

  pgo_lock(&g_pgo_save_lock);

  AirPgoProfile merged;
  air_pgo_profile_init(&merged);

  /* If destination exists and is non-empty, load it first for lossless merge. */
  FILE *probe = fopen(path, "rb");
  if (probe) {
    int first = fgetc(probe);
    fclose(probe);
    if (first != EOF && !pgo_load_into_unlocked(&merged, path)) {
      air_pgo_profile_free(&merged);
      pgo_unlock(&g_pgo_save_lock);
      return 0;
    }
  }

  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  int ok = 1;
  for (unsigned i = 0; i < prof->count; i++) {
    const AirPgoEntry *e = &prof->entries[i];
    if (!pgo_add_unlocked(&merged, e->name, e->cfg_hash, e->counts,
                          e->nblocks, e->branch_prob)) {
      ok = 0;
      break;
    }
  }
  pgo_unlock(&mprof->lock);

  if (ok && merged.count > 1u)
    qsort(merged.entries, merged.count, sizeof *merged.entries, pgo_entry_cmp);

  if (ok) ok = pgo_write_atomic(&merged, path);

  air_pgo_profile_free(&merged);
  pgo_unlock(&g_pgo_save_lock);
  return ok;
}

/* ---- CFG-aware hint derivation ---- */

uint64_t air_pgo_cfg_hash(const AirFunction *f) {
  if (!f || !f->block || !f->nb) return 0;
  uint64_t h = UINT64_C(14695981039346656037);
  unsigned char tmp[12];
  put_le32(tmp, f->nb);
  h = fnv1a_bytes(tmp, 4, h);
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint8_t norm_exit = 0;
    uint32_t target = 0;
    uint32_t fall = (k + 1u < f->nb) ? (uint32_t)(k + 1u) : UINT32_MAX;
    if (b->exit == AIR_JMP) {
      norm_exit = 1u;
      target = b->target;
      fall = UINT32_MAX;
    } else if (b->exit == AIR_JNZ) {
      norm_exit = 2u;
      target = b->target;
    } else if (b->exit == AIR_RET || b->exit == AIR_JMPI ||
               b->exit == AIR_SWITCH) {
      fall = UINT32_MAX;
    }
    tmp[0] = norm_exit;
    tmp[1] = 0;
    tmp[2] = 0;
    tmp[3] = 0;
    put_le32(tmp + 4, target);
    put_le32(tmp + 8, fall);
    h = fnv1a_bytes(tmp, sizeof tmp, h);
  }
  return h;
}

static void count_cfg_preds(const AirFunction *f, uint32_t *preds) {
  unsigned nb = f->nb;
  if (nb > 0) preds[0] = 1u; /* Function entry has an implicit incoming edge. */
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMP) {
      if (b->target < nb) preds[b->target]++;
    } else if (b->exit == AIR_JNZ) {
      if (b->target < nb) preds[b->target]++;
      if (k + 1u < nb) preds[k + 1u]++;
    } else if (b->exit == AIR_NEXT) {
      if (k + 1u < nb) preds[k + 1u]++;
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < nb) preds[sw->default_block]++;
      if (f->switch_cases && sw->start <= f->nswitch_cases &&
          sw->count <= f->nswitch_cases - sw->start) {
        for (unsigned j = 0; j < sw->count; j++) {
          unsigned blk = f->switch_cases[sw->start + j].block;
          if (blk < nb) preds[blk]++;
        }
      }
    }
    if (f->v) {
      for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
        if (f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < nb)
          preds[(unsigned)f->v[i].aux]++;
      }
    }
  }
}

int air_pgo_derive_hints(const AirFunction *f, const uint64_t *raw_counts,
                         unsigned ncounts, AirPgoHints *out) {
  if (!out) return 0;
  *out = (AirPgoHints){0};
  if (!f || !f->block || !f->nb || !raw_counts || ncounts != f->nb)
    return 0;

  unsigned nb = f->nb;
  uint32_t *bc = (uint32_t *)malloc((size_t)nb * sizeof *bc);
  uint16_t *bp = (uint16_t *)malloc((size_t)nb * sizeof *bp);
  uint32_t *preds = (uint32_t *)calloc(nb, sizeof *preds);
  if (!bc || !bp || !preds) {
    free(bc);
    free(bp);
    free(preds);
    return 0;
  }

  for (unsigned k = 0; k < nb; k++) {
    uint64_t v = raw_counts[k];
    bc[k] = v > (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)v;
    bp[k] = AIR_PGO_PROB_NEUTRAL;
  }

  count_cfg_preds(f, preds);

  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit != AIR_JNZ) continue;
    uint64_t c = raw_counts[k];
    if (c == 0) continue;

    unsigned t = b->target;
    unsigned fl = k + 1u;
    if (t == fl) continue;

    uint64_t ct = (t < nb) ? raw_counts[t] : 0;
    uint64_t cf = (fl < nb) ? raw_counts[fl] : 0;
    int t_sole = (t < nb && preds[t] == 1u);
    int f_sole = (fl < nb && preds[fl] == 1u);

    uint64_t taken = 0;
    uint64_t total = c;
    if (t_sole && !f_sole) {
      taken = ct > c ? c : ct;
    } else if (f_sole && !t_sole) {
      uint64_t nt = cf > c ? c : cf;
      taken = c - nt;
    } else if (ct > 0 || cf > 0) {
      total = sat_add_u64(ct, cf);
      taken = ct > total ? total : ct;
    } else {
      continue;
    }

    if (total == 0) continue;
    uint64_t q16;
    if (taken >= total) {
      q16 = 65535u;
    } else if (total > UINT64_MAX / 65535u) {
      q16 = (uint64_t)(((double)taken / (double)total) * 65535.0);
    } else {
      q16 = (taken * 65535u) / total;
    }
    if (q16 > 65535u) q16 = 65535u;
    bp[k] = (uint16_t)q16;
  }

  free(preds);
  out->block_counts = bc;
  out->branch_prob = bp;
  out->nb = nb;
  return 1;
}

void air_pgo_hints_free(AirPgoHints *h) {
  if (!h) return;
  free(h->block_counts);
  free(h->branch_prob);
  memset(h, 0, sizeof *h);
}

int air_pgo_attach(AirFunction *f, const AirPgoProfile *prof,
                   const char *name, AirPgoHints *out) {
  if (!f || !f->block || !f->nb || !prof || !name || !*name || !out)
    return 0;
  *out = (AirPgoHints){0};

  uint64_t cfg_hash = air_pgo_cfg_hash(f);
  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  int idx = pgo_find_index_unlocked(prof, name, cfg_hash, f->nb, 1);
  if (idx < 0)
    idx = pgo_find_index_unlocked(prof, name, 0, f->nb, 1);
  int ok = 0;
  if (idx >= 0)
    ok = air_pgo_derive_hints(f, prof->entries[idx].counts, f->nb, out);
  pgo_unlock(&mprof->lock);

  if (!ok) return 0;
  f->block_counts = out->block_counts;
  f->branch_prob = out->branch_prob;
  return 1;
}

/* ---- IR-level basic-block counter instrumentation ---- */

unsigned air_pgo_emit_value(AirFunction *f, AirValue v) {
  if (!f || f->nv >= AIR_MAX_VALUES) return UINT32_MAX;
  if (f->nv >= f->vcap) {
    unsigned ncap = f->vcap ? f->vcap * 2u : 64u;
    if (ncap <= f->vcap) return UINT32_MAX;
    if (ncap > AIR_MAX_VALUES) ncap = AIR_MAX_VALUES;
    if (ncap <= f->nv) return UINT32_MAX;
    AirValue *grown = (AirValue *)realloc(f->v, (size_t)ncap * sizeof *grown);
    if (!grown) return UINT32_MAX;
    f->v = grown;
    f->vcap = ncap;
  }
  unsigned id = f->nv++;
  f->v[id] = v;
  return id;
}

int air_pgo_instrument_cb(AirFunction *f,
                          unsigned (*emit_counter_ptr)(void *ctx, AirFunction *f,
                                                       unsigned block_idx),
                          void *ctx) {
  if (!f || !f->block || !f->nb || !emit_counter_ptr) return 0;
  if (!f->skip_verify && !air_valid(f)) return 0;
  if (f->nv > AIR_MAX_VALUES || f->nb > (AIR_MAX_VALUES - f->nv) / 5u)
    return 0;

  unsigned old_nv = f->nv;
  unsigned est_cap = old_nv + f->nb * 8u;
  if (est_cap > AIR_MAX_VALUES) est_cap = AIR_MAX_VALUES;
  if (est_cap < 64u) est_cap = 64u;

  AirValue *new_v = (AirValue *)malloc((size_t)est_cap * sizeof *new_v);
  AirBlock *new_blk = (AirBlock *)malloc((size_t)f->nb * sizeof *new_blk);
  unsigned *remap = (unsigned *)malloc((size_t)(old_nv ? old_nv : 1u) * sizeof *remap);
  AirCall *new_calls = f->ncalls
                           ? (AirCall *)malloc((size_t)f->ncalls * sizeof *new_calls)
                           : NULL;
  AirCallArg *new_cargs = f->ncall_args
                              ? (AirCallArg *)malloc((size_t)f->ncall_args * sizeof *new_cargs)
                              : NULL;

  if (!new_v || !new_blk || !remap || (f->ncalls && !new_calls) ||
      (f->ncall_args && !new_cargs)) {
    free(new_v);
    free(new_blk);
    free(remap);
    free(new_calls);
    free(new_cargs);
    return 0;
  }

  memcpy(new_blk, f->block, (size_t)f->nb * sizeof *new_blk);
  if (f->ncalls) memcpy(new_calls, f->calls, (size_t)f->ncalls * sizeof *new_calls);
  if (f->ncall_args)
    memcpy(new_cargs, f->call_args, (size_t)f->ncall_args * sizeof *new_cargs);

  AirFunction out = *f;
  out.v = new_v;
  out.nv = 0;
  out.vcap = est_cap;
  out.block = new_blk;
  out.bcap = f->nb;
  out.calls = new_calls;
  out.call_args = new_cargs;
  /* Instrumenting a function changes block value indices; clear stale PGO arrays
   * on the temporary copy if any were borrowed (caller can re-attach if needed). */
  out.block_counts = NULL;
  out.branch_prob = NULL;

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *ob = &f->block[k];
    AirBlock *nb = &out.block[k];
    unsigned old_start = ob->start;
    unsigned old_end = ob->end;
    unsigned new_start = out.nv;
    unsigned i = old_start;

    /* Preserve leading AIR_ARG instructions at block entry so incoming ABI
     * argument registers are captured before counter address/value loads. */
    while (i < old_end && f->v[i].op == AIR_ARG) {
      remap[i] = out.nv;
      if (air_pgo_emit_value(&out, f->v[i]) == UINT32_MAX) goto fail;
      i++;
    }

    nb->start = new_start;
    unsigned v_ptr = emit_counter_ptr(ctx, &out, k);
    if (v_ptr == UINT32_MAX || v_ptr < new_start || v_ptr >= out.nv)
      goto fail;

    int line = ob->line;
    unsigned v_cur = air_pgo_emit_value(&out, (AirValue){
        .op = AIR_LOAD, .type = AIR_U64, .a = v_ptr, .aux = 8, .line = line});
    unsigned v_one = air_pgo_emit_value(&out, (AirValue){
        .op = AIR_IMM, .type = AIR_U64, .imm = 1u, .line = line});
    unsigned v_next = air_pgo_emit_value(&out, (AirValue){
        .op = AIR_ADD, .type = AIR_U64, .a = v_cur, .b = v_one, .line = line});
    unsigned v_store = air_pgo_emit_value(&out, (AirValue){
        .op = AIR_STORE, .type = AIR_U64, .a = v_ptr, .b = v_next, .aux = 8, .line = line});
    if (v_cur == UINT32_MAX || v_one == UINT32_MAX ||
        v_next == UINT32_MAX || v_store == UINT32_MAX)
      goto fail;

    for (; i < old_end; i++) {
      AirValue v = f->v[i];
      int ar = air_arity(v.op);
      if (ar >= 1) v.a = remap[v.a];
      if (ar >= 2) v.b = remap[v.b];
      if (ar == 3) v.c = remap[v.c];
      if (v.op == AIR_CALL && !f->calls[v.aux].is_short)
        v.a = remap[v.a];
      unsigned id = air_pgo_emit_value(&out, v);
      if (id == UINT32_MAX) goto fail;
      remap[i] = id;
    }

    nb->end = out.nv;
    if (air_exit_has_value(nb->exit))
      nb->result = remap[ob->result];
  }

  for (unsigned j = 0; j < out.ncall_args; j++) {
    if (out.call_args[j].val < old_nv)
      out.call_args[j].val = remap[out.call_args[j].val];
  }
  for (unsigned j = 0; j < out.ncalls; j++) {
    if (out.calls[j].has_vargc_val && out.calls[j].vargc_val < old_nv)
      out.calls[j].vargc_val = remap[out.calls[j].vargc_val];
  }

  if (!f->skip_verify && !air_valid(&out)) goto fail;

  if (f->vcap > 0) free(f->v);
  f->v = out.v;
  f->nv = out.nv;
  f->vcap = out.vcap;
  memcpy(f->block, out.block, (size_t)f->nb * sizeof *f->block);
  if (f->ncalls) memcpy(f->calls, out.calls, (size_t)f->ncalls * sizeof *f->calls);
  if (f->ncall_args)
    memcpy(f->call_args, out.call_args, (size_t)f->ncall_args * sizeof *f->call_args);

  free(out.block);
  free(out.calls);
  free(out.call_args);
  free(remap);
  return 1;

fail:
  free(out.v);
  free(out.block);
  free(out.calls);
  free(out.call_args);
  free(remap);
  return 0;
}

typedef struct {
  uint64_t *counters;
  unsigned max_counters;
} AirPgoDirectCtx;

static unsigned pgo_emit_direct_ptr(void *ctx, AirFunction *f,
                                    unsigned block_idx) {
  const AirPgoDirectCtx *dc = (const AirPgoDirectCtx *)ctx;
  if (!dc || block_idx >= dc->max_counters) return UINT32_MAX;
  uint64_t addr = (uint64_t)(uintptr_t)&dc->counters[block_idx];
  return air_pgo_emit_value(f, (AirValue){
      .op = AIR_IMM,
      .type = AIR_U64,
      .imm = addr,
      .line = f->block[block_idx].line,
  });
}

int air_pgo_instrument_direct(AirFunction *f, uint64_t *counters,
                              unsigned max_counters, unsigned *used_out) {
  if (used_out) *used_out = 0;
  if (!f || !counters || !f->nb || f->nb > max_counters) return 0;
  AirPgoDirectCtx dc = {.counters = counters, .max_counters = max_counters};
  if (!air_pgo_instrument_cb(f, pgo_emit_direct_ptr, &dc))
    return 0;
  if (used_out) *used_out = f->nb;
  return 1;
}
