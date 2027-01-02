#include "air/pgo.h"
#include "air/atomic_rmw.h"
#include "air/block_ir.h"
#include "air/sort.h"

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
#  include <errno.h>
#  include <fcntl.h>
#  include <sys/file.h>
#  include <unistd.h>
#  define air_pgo_getpid() ((unsigned long)getpid())
#endif

/* The trailer magic is AIR_PGO_MAP_MAGIC ("AIRPGO02"); early writers
 * emitted "AIRPGO01", so keep reading that legacy spelling. */
#define AIR_PGO_MAP_MAGIC_LEGACY "AIRPGO01"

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

static uint64_t fp_u8(uint64_t h, uint8_t v) {
  return fnv1a_bytes(&v, sizeof v, h);
}

static uint64_t fp_u32(uint64_t h, uint32_t v) {
  unsigned char b[4];
  put_le32(b, v);
  return fnv1a_bytes(b, sizeof b, h);
}

static uint64_t fp_u64(uint64_t h, uint64_t v) {
  unsigned char b[8];
  put_le64(b, v);
  return fnv1a_bytes(b, sizeof b, h);
}

static uint64_t fp_str(uint64_t h, const char *s) {
  size_t n = s ? strlen(s) : 0;
  h = fp_u32(h, (uint32_t)n);
  return n ? fnv1a_bytes(s, n, h) : h;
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

/* Blend two Q16 probabilities by how often each sample's block executed, so a
 * short run cannot override a long one (last-writer-wins was misleading when
 * several training processes merged into one profile). */
static uint16_t pgo_mix_prob(uint16_t old_p, uint64_t old_w, uint16_t new_p,
                             uint64_t new_w) {
  if (new_w == 0) return old_p;
  if (old_w == 0) return new_p;
#if defined(__SIZEOF_INT128__)
  unsigned __int128 num = (unsigned __int128)old_p * old_w +
                          (unsigned __int128)new_p * new_w;
  unsigned __int128 den = (unsigned __int128)old_w + new_w;
  return (uint16_t)((num + den / 2u) / den);
#else
  /* Fold both weights into 32 bits while preserving their ratio. */
  while ((old_w >> 32) || (new_w >> 32)) {
    old_w = (old_w >> 1) | (old_w & 1u);
    new_w = (new_w >> 1) | (new_w & 1u);
  }
  uint64_t den = old_w + new_w;
  if (!den) return new_p;
  return (uint16_t)(((uint64_t)old_p * old_w + (uint64_t)new_p * new_w +
                     den / 2u) / den);
#endif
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
    if (branch_prob) {
      if (!dst->branch_prob) {
        dst->branch_prob = (uint16_t *)malloc((size_t)nblocks * sizeof *dst->branch_prob);
        if (dst->branch_prob)
          memcpy(dst->branch_prob, branch_prob, (size_t)nblocks * sizeof *dst->branch_prob);
      } else {
        /* Mix before accumulating counts so each side keeps its own weight. */
        for (unsigned i = 0; i < nblocks; i++)
          dst->branch_prob[i] = pgo_mix_prob(dst->branch_prob[i], dst->counts[i],
                                            branch_prob[i], counts[i]);
      }
    }
    for (unsigned i = 0; i < nblocks; i++)
      dst->counts[i] = sat_add_u64(dst->counts[i], counts[i]);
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

int air_pgo_profile_find_by_name(const AirPgoProfile *prof, const char *name,
                                 uint64_t *entry_count_out,
                                 unsigned *nblocks_out,
                                 uint64_t *counts_buf, unsigned buf_cap) {
  if (!prof || !name || !*name) return 0;
  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  int match = -1;
  for (unsigned i = 0; i < prof->count; i++) {
    if (!strcmp(prof->entries[i].name, name)) {
      if (match >= 0) {
        /* Ambiguous multi-TU static symbol name: decline rather than guess. */
        pgo_unlock(&mprof->lock);
        return 0;
      }
      match = (int)i;
    }
  }
  int found = 0;
  if (match >= 0) {
    const AirPgoEntry *e = &prof->entries[match];
    if (entry_count_out) *entry_count_out = e->nblocks ? e->counts[0] : 0;
    if (nblocks_out) *nblocks_out = e->nblocks;
    if (counts_buf && buf_cap && e->nblocks) {
      unsigned ncopy = e->nblocks < buf_cap ? e->nblocks : buf_cap;
      memcpy(counts_buf, e->counts, (size_t)ncopy * sizeof *counts_buf);
    }
    found = 1;
  }
  pgo_unlock(&mprof->lock);
  return found;
}

static int pgo_load_into_unlocked(AirPgoProfile *dst, const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return 0;

  unsigned char hdr[AIR_PGO_HEADER_SIZE];
  if (fread(hdr, 1, sizeof hdr, fp) != sizeof hdr ||
      memcmp(hdr, AIR_PGO_MAGIC, AIR_PGO_MAGIC_LEN) != 0 ||
      get_le32(hdr + 8) != AIR_PGO_VERSION ||
      get_le64(hdr + 32) != 0u /* reserved must be zero */) {
    fclose(fp);
    return 0;
  }
  uint32_t nfuncs = get_le32(hdr + 12);
  uint64_t total_execs = get_le64(hdr + 16);
  uint64_t build_id = get_le64(hdr + 24);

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
  if (dst->build_id && build_id && dst->build_id != build_id) {
    fclose(fp);
    return 0;
  }
  if (build_id) dst->build_id = build_id;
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
  prof->build_id = tmp.build_id;
  prof->ht = tmp.ht;
  prof->ht_cap = tmp.ht_cap;
  pgo_unlock(&prof->lock);
  return 1;
}

void air_pgo_profile_set_build_id(AirPgoProfile *prof, uint64_t build_id) {
  if (!prof) return;
  pgo_lock(&prof->lock);
  prof->build_id = build_id;
  pgo_unlock(&prof->lock);
}

uint64_t air_pgo_profile_get_build_id(const AirPgoProfile *prof) {
  if (!prof) return 0;
  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  uint64_t build_id = prof->build_id;
  pgo_unlock(&mprof->lock);
  return build_id;
}

static inline int pgo_entry_less(AirPgoEntry x, AirPgoEntry y) {
  int c = strcmp(x.name, y.name);
  if (c != 0) return c < 0;
  if (x.cfg_hash != y.cfg_hash) return x.cfg_hash < y.cfg_hash;
  return x.nblocks < y.nblocks;
}

AIR_DEFINE_SORT(pgo_sort_entries, AirPgoEntry, pgo_entry_less)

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

  unsigned char hdr[AIR_PGO_HEADER_SIZE];
  memset(hdr, 0, sizeof hdr);
  memcpy(hdr, AIR_PGO_MAGIC, AIR_PGO_MAGIC_LEN);
  put_le32(hdr + 8, AIR_PGO_VERSION);
  put_le32(hdr + 12, st->count);
  put_le64(hdr + 16, st->total_execs);
  put_le64(hdr + 24, st->build_id);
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

  int flush_failed = fflush(fp) != 0;
  if (fclose(fp) != 0 || flush_failed) {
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

#if defined(_WIN32) || defined(_WIN64)
typedef struct {
  HANDLE h;
} PgoFileLock;
static int pgo_file_lock(PgoFileLock *lk, const char *path) {
  size_t len = strlen(path) + sizeof ".lock";
  char *lock_path = (char *)malloc(len);
  if (!lock_path) return 0;
  snprintf(lock_path, len, "%s.lock", path);
  lk->h = CreateFileA(lock_path, GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);
  free(lock_path);
  if (lk->h == INVALID_HANDLE_VALUE) {
    lk->h = NULL;
    return 0;
  }
  OVERLAPPED ov = {0};
  if (!LockFileEx(lk->h, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov)) {
    CloseHandle(lk->h);
    lk->h = NULL;
    return 0;
  }
  return 1;
}
static void pgo_file_unlock(PgoFileLock *lk) {
  if (!lk->h) return;
  OVERLAPPED ov = {0};
  (void)UnlockFileEx(lk->h, 0, 1, 0, &ov);
  CloseHandle(lk->h);
  lk->h = NULL;
}
#else
typedef struct {
  int fd;
} PgoFileLock;
static int pgo_file_lock(PgoFileLock *lk, const char *path) {
  size_t len = strlen(path) + sizeof ".lock";
  char *lock_path = (char *)malloc(len);
  if (!lock_path) return 0;
  snprintf(lock_path, len, "%s.lock", path);
  int fd = open(lock_path, O_RDWR | O_CREAT, 0666);
  free(lock_path);
  if (fd < 0) return 0;
  while (flock(fd, LOCK_EX) != 0) {
    if (errno != EINTR) {
      close(fd);
      return 0;
    }
  }
  lk->fd = fd;
  return 1;
}
static void pgo_file_unlock(PgoFileLock *lk) {
  if (lk->fd < 0) return;
  (void)flock(lk->fd, LOCK_UN);
  close(lk->fd);
  lk->fd = -1;
}
#endif

int air_pgo_profile_merge_save(const AirPgoProfile *prof, const char *path) {
  if (!prof || !path || !*path) return 0;

  pgo_lock(&g_pgo_save_lock);

  /* Cross-process serialization: the in-process lock above cannot order two
   * training runs (or two compiler processes) merging the same profile path.
   * The lock file is stable across the atomic rename of the profile itself. */
  PgoFileLock flock_state;
#if defined(_WIN32) || defined(_WIN64)
  flock_state.h = NULL;
#else
  flock_state.fd = -1;
#endif
  if (!pgo_file_lock(&flock_state, path)) {
    pgo_unlock(&g_pgo_save_lock);
    return 0;
  }

  AirPgoProfile merged;
  air_pgo_profile_init(&merged);

  /* If destination exists and is non-empty, load it first for lossless merge. */
  int have_existing = 0;
  FILE *probe = fopen(path, "rb");
  if (probe) {
    int first = fgetc(probe);
    fclose(probe);
    if (first != EOF) {
      have_existing = 1;
      if (!pgo_load_into_unlocked(&merged, path)) {
        air_pgo_profile_free(&merged);
        pgo_file_unlock(&flock_state);
        pgo_unlock(&g_pgo_save_lock);
        return 0;
      }
    }
  }

  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  int ok = 1;
  uint64_t prof_build_id = prof->build_id;
  /* An entry never carries its own identity, only the file header does.
   * Merging counts of unknown provenance into an identified profile (or
   * stamping an anonymous file with the incoming identity) would make the
   * header describe data it was not trained on. Require equal identities
   * once a destination profile exists; a fresh destination adopts the
   * incoming identity. Callers that know better can relabel explicitly
   * with air_pgo_profile_set_build_id() before merging. */
  if (have_existing) {
    if (merged.build_id != prof_build_id) ok = 0;
  } else {
    merged.build_id = prof_build_id;
  }
  for (unsigned i = 0; ok && i < prof->count; i++) {
    const AirPgoEntry *e = &prof->entries[i];
    if (!pgo_add_unlocked(&merged, e->name, e->cfg_hash, e->counts,
                          e->nblocks, e->branch_prob)) {
      ok = 0;
      break;
    }
  }
  pgo_unlock(&mprof->lock);

  if (ok && merged.count > 1u)
    pgo_sort_entries(merged.entries, merged.count);

  if (ok) ok = pgo_write_atomic(&merged, path);

  air_pgo_profile_free(&merged);
  pgo_file_unlock(&flock_state);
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
    /* Normalize each exit to (kind, target, fallthrough). The kind must be
       distinct per exit opcode: RET, JMPI and SWITCH have no explicit target
       but are different topology. */
    uint8_t norm_exit = 0;
    uint32_t target = 0;
    uint32_t fall = (k + 1u < f->nb) ? (uint32_t)(k + 1u) : UINT32_MAX;
    switch (b->exit) {
    case AIR_JMP:
      norm_exit = 1u;
      target = b->target;
      fall = UINT32_MAX;
      break;
    case AIR_JNZ:
      norm_exit = 2u;
      target = b->target;
      fall = air_jnz_false(b, k);
      break;
    case AIR_NEXT:
      norm_exit = 3u;
      break;
    case AIR_RET:
      norm_exit = 4u;
      fall = UINT32_MAX;
      break;
    case AIR_JMPI:
      norm_exit = 5u;
      fall = UINT32_MAX;
      break;
    case AIR_SWITCH:
      norm_exit = 6u;
      fall = UINT32_MAX;
      break;
    default:
      norm_exit = 7u;
      break;
    }
    tmp[0] = norm_exit;
    tmp[1] = 0;
    tmp[2] = 0;
    tmp[3] = 0;
    put_le32(tmp + 4, target);
    put_le32(tmp + 8, fall);
    h = fnv1a_bytes(tmp, sizeof tmp, h);
    /* A switch's successors live in the switch tables, not in target/fall. */
    if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      put_le32(tmp, sw->default_block);
      put_le32(tmp + 4, sw->count);
      h = fnv1a_bytes(tmp, 8, h);
      if (f->switch_cases && sw->start <= f->nswitch_cases &&
          sw->count <= f->nswitch_cases - sw->start) {
        for (unsigned j = 0; j < sw->count; j++) {
          put_le32(tmp, f->switch_cases[sw->start + j].block);
          h = fnv1a_bytes(tmp, 4, h);
        }
      }
    }
  }
  return h;
}

uint64_t air_pgo_build_id(uint64_t config_bits) {
  uint64_t h = UINT64_C(14695981039346656037);
  h = fnv1a_bytes("AIRPGO-BUILD", 12, h);
  h = fp_u32(h, AIR_PGO_VERSION);
  h = fp_u32(h, 1u); /* build-id revision */
  h = fp_u64(h, config_bits);
  return h;
}

uint64_t air_pgo_fn_fingerprint(const AirFunction *f, const char *name,
                               uint64_t build_id) {
  uint64_t h = UINT64_C(14695981039346656037);
  h = fnv1a_bytes("AIRPGO-FN", 9, h);
  h = fp_u32(h, 4u); /* fingerprint revision: native AirOp ordinal migration */
  h = fp_u64(h, build_id);
  h = fp_str(h, name ? name : "");
  if (!f) return h;

  h = fp_u32(h, f->argc);
  for (unsigned i = 0; i < f->argc; i++)
    h = fp_u8(h, f->param_f64 ? (f->param_f64[i] ? 1u : 0u) : 0u);
  if (f->param_stack) {
    for (unsigned i = 0; i < f->argc; i++) {
      h = fp_u32(h, f->param_stack[i].size);
      h = fp_u32(h, f->param_stack[i].align);
    }
  }
  h = fp_u8(h, f->ret_f64 ? 1u : 0u);
  h = fp_u8(h, f->is_vararg ? 1u : 0u);
  h = fp_u8(h, f->sysv_ret_abi);

  h = fp_u32(h, f->nvars);
  for (unsigned i = 0; f->vars && i < f->nvars; i++)
    h = fp_u8(h, (uint8_t)f->vars[i].type);

  h = fp_u32(h, f->ncalls);
  for (unsigned i = 0; f->calls && i < f->ncalls; i++) {
    const AirCall *c = &f->calls[i];
    h = fp_u32(h, c->arg_start);
    h = fp_u32(h, c->nargs);
    h = fp_u8(h, c->ret_f64);
    h = fp_u8(h, c->is_vararg);
    h = fp_u8(h, c->is_short);
    h = fp_u8(h, c->has_vargc_val);
    h = fp_u8(h, c->frame_read_only);
    h = fp_u8(h, c->is_self_tail);
    h = fp_u8(h, c->is_sibling_tail);
    h = fp_u8(h, c->sysv_ret_abi);
    h = fp_u32(h, (uint32_t)c->vargc_imm);
    h = fp_u32(h, c->vargc_val);
    h = fp_u32(h, (uint32_t)c->sysv_ret_offset);
    h = fp_u8(h, c->x64_skip_rax_setup);
    h = fp_u8(h, c->x64_ms_abi);
    h = fp_u8(h, c->x64_tls_gd);
    h = fp_u32(h, c->vararg_fixed);
  }
  h = fp_u32(h, f->ncall_args);
  for (unsigned i = 0; f->call_args && i < f->ncall_args; i++) {
    const AirCallArg *a = &f->call_args[i];
    h = fp_u32(h, a->val);
    h = fp_u8(h, a->is_f64);
    h = fp_u32(h, a->on_stack.size);
    h = fp_u32(h, a->on_stack.align);
  }

  h = fp_u32(h, f->nswitches);
  for (unsigned i = 0; f->switches && i < f->nswitches; i++) {
    h = fp_u32(h, f->switches[i].start);
    h = fp_u32(h, f->switches[i].count);
    h = fp_u32(h, f->switches[i].default_block);
  }
  h = fp_u32(h, f->nswitch_cases);
  for (unsigned i = 0; f->switch_cases && i < f->nswitch_cases; i++) {
    h = fp_u64(h, f->switch_cases[i].key);
    h = fp_u32(h, f->switch_cases[i].block);
    h = fp_u64(h, f->switch_cases[i].span);
  }

  h = fp_u32(h, f->nasms);
  for (unsigned i = 0; f->asms && i < f->nasms; i++) {
    const AirRawAsm *a = &f->asms[i];
    h = fp_u32(h, a->len);
    h = fp_u32(h, a->reloc_start);
    h = fp_u32(h, a->nrelocs);
    h = fp_u8(h, a->x64_fragment);
    if (a->bytes && a->len) h = fnv1a_bytes(a->bytes, a->len, h);
  }

  /* Address-like immediates (direct call targets) change with ASLR/JIT
   * layout, so exclude their value while retaining the surrounding IR shape. */
  unsigned char *imm_is_callee = NULL;
  if (f->v && f->nv) {
    imm_is_callee = (unsigned char *)calloc(f->nv, 1u);
    if (imm_is_callee && f->calls) {
      for (unsigned i = 0; i < f->nv; i++) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_CALL && (unsigned)v->aux < f->ncalls &&
            !f->calls[v->aux].is_short && v->a < f->nv)
          imm_is_callee[v->a] = 1u;
      }
    }
  }
  h = fp_u32(h, f->nv);
  for (unsigned i = 0; f->v && i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    h = fp_u8(h, (uint8_t)v->op);
    h = fp_u8(h, (uint8_t)v->type);
    h = fp_u32(h, v->a);
    h = fp_u32(h, v->b);
    h = fp_u32(h, v->c);
    /* Exclude TU-order symbol indices on DATA_ADDR/SHORT_ADDR so function
     * layout reordering and edits to unrelated neighbors keep stable hashes. */
    if (v->op != AIR_DATA_ADDR && v->op != AIR_SHORT_ADDR)
      h = fp_u32(h, (uint32_t)v->aux);
    if (v->op != AIR_IMM || !imm_is_callee || !imm_is_callee[i])
      h = fp_u64(h, v->imm);
  }
  free(imm_is_callee);

  h = fp_u32(h, f->nb);
  for (unsigned k = 0; f->block && k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    h = fp_u32(h, b->start);
    h = fp_u32(h, b->end);
    h = fp_u32(h, b->result);
    h = fp_u32(h, b->target);
    h = fp_u8(h, (uint8_t)b->exit);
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
      unsigned fl = air_jnz_false(b, k);
      if (fl < nb) preds[fl]++;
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
    unsigned fl = air_jnz_false(b, k);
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

  AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
  pgo_lock(&mprof->lock);
  uint64_t build_id = prof->build_id;
  uint64_t fn_fp = air_pgo_fn_fingerprint(f, name, build_id);
  int idx = pgo_find_index_unlocked(prof, name, fn_fp, f->nb, 1);
  /* Unhashed legacy entries may only satisfy an equally unhashed profile;
   * a fingerprinted profile never wildcard-matches changed IR. */
  if (idx < 0 && build_id == 0)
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

static int pgo_instrument_cb(AirFunction *f,
                             unsigned (*emit_counter_ptr)(void *ctx, AirFunction *f,
                                                          unsigned block_idx),
                             void *ctx, AirAllocation *alloc,
                             AirOptimizerScratch *scratch, int atomic) {
  if (!f || !f->block || !f->nb || !emit_counter_ptr) return 0;
  if (!f->skip_verify && !air_valid(f)) return 0;
  if (f->nv > AIR_MAX_VALUES || f->nb > (AIR_MAX_VALUES - f->nv) / 6u)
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

    int line = air_block_line(f, k);
    unsigned v_one = air_pgo_emit_value(&out, (AirValue){
        .op = AIR_IMM, .type = AIR_U64, .imm = 1u, .line = line});
    if (v_one == UINT32_MAX) goto fail;
    if (atomic) {
      AirValue rmw;
      /* Exact atomic add for AOT multi-threaded training sessions. */
      if (!air_rmw_value(AIR_U64, v_ptr, v_one,
                         (AirRmw){.op = AIR_RMW_ADD, .bytes = 8,
                                  .signed_old = false}, &rmw) ||
          air_pgo_emit_value(&out, rmw) == UINT32_MAX)
        goto fail;
    } else {
      /* Fast non-atomic increment for Tier-1 JIT live-PGO heuristic counters:
       * avoids a ~20-cycle LOCK/barrier stall on every basic block entry. */
      unsigned v_cur = air_pgo_emit_value(&out, (AirValue){
          .op = AIR_LOAD, .type = AIR_U64, .a = v_ptr, .aux = 8, .line = line});
      unsigned v_inc = v_cur == UINT32_MAX ? UINT32_MAX : air_pgo_emit_value(&out, (AirValue){
          .op = AIR_ADD, .type = AIR_U64, .a = v_cur, .b = v_one, .line = line});
      if (v_inc == UINT32_MAX ||
          air_pgo_emit_value(&out, (AirValue){
              .op = AIR_STORE, .type = AIR_U64, .a = v_ptr, .b = v_inc,
              .aux = 8, .line = line}) == UINT32_MAX)
        goto fail;
    }

    for (; i < old_end; i++) {
      AirValue v = f->v[i];
      int ar = air_mode_arity(v.op, v.aux);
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
  /* Compute liveness on private IR. An allocation failure must not publish
     counter operations whose map reservation is about to be dropped. */
  if (alloc && !air_optimize_target_scratch(&out, alloc, 0, scratch)) goto fail;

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

int air_pgo_instrument_cb(AirFunction *f,
                          unsigned (*emit_counter_ptr)(void *ctx, AirFunction *f,
                                                       unsigned block_idx),
                          void *ctx) {
  return pgo_instrument_cb(f, emit_counter_ptr, ctx, NULL, NULL, 1);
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
      .line = air_block_line(f, block_idx),
  });
}

int air_pgo_instrument_direct(AirFunction *f, uint64_t *counters,
                              unsigned max_counters, unsigned *used_out) {
  if (used_out) *used_out = 0;
  if (!f || !counters || !f->nb || f->nb > max_counters) return 0;
  AirPgoDirectCtx dc = {.counters = counters, .max_counters = max_counters};
  if (!pgo_instrument_cb(f, pgo_emit_direct_ptr, &dc, NULL, NULL, 1))
    return 0;
  if (used_out) *used_out = f->nb;
  return 1;
}

int air_pgo_instrument_direct_relaxed(AirFunction *f, uint64_t *counters,
                                      unsigned max_counters, unsigned *used_out) {
  if (used_out) *used_out = 0;
  if (!f || !counters || !f->nb || f->nb > max_counters) return 0;
  AirPgoDirectCtx dc = {.counters = counters, .max_counters = max_counters};
  if (!pgo_instrument_cb(f, pgo_emit_direct_ptr, &dc, NULL, NULL, 0))
    return 0;
  if (used_out) *used_out = f->nb;
  return 1;
}


/* ---- AOT block-map, counter-session & LE serialization ---- */

void air_pgo_map_init(AirPgoMap *map, uint32_t max_counters) {
  if (!map) return;
  memset(map, 0, sizeof *map);
  map->max_counters = max_counters ? max_counters : UINT32_MAX;
}

void air_pgo_map_free(AirPgoMap *map) {
  if (!map) return;
  for (uint32_t i = 0; i < map->count; i++)
    free(map->fns[i].name);
  free(map->fns);
  memset(map, 0, sizeof *map);
}

void air_pgo_map_set_build_id(AirPgoMap *map, uint64_t build_id) {
  if (!map) return;
  __atomic_store_n(&map->build_id, build_id, __ATOMIC_RELEASE);
}

static int pgo_map_alloc(AirPgoMap *map, const char *name, uint32_t nb,
                         uint64_t cfg_hash, uint32_t *base_idx_out,
                         uint32_t pending) {
  if (!map || !name || !*name || !nb || nb > AIR_MAX_BLOCKS || !base_idx_out)
    return 0;
  size_t nlen = strlen(name);
  if (nlen == 0 || nlen > 65535u) return 0;

  pgo_lock(&map->lock);
  uint32_t limit = map->max_counters ? map->max_counters : UINT32_MAX;
  /* Never hand out slots past the counter buffer a session actually bound. */
  if (map->counter_limit && map->counter_limit < limit) limit = map->counter_limit;
  if (nb > limit || map->total_counters > limit - nb) {
    pgo_unlock(&map->lock);
    return 0;
  }

  if (map->count == map->cap) {
    uint32_t ncap = map->cap ? map->cap * 2u : 256u;
    if (ncap <= map->cap) {
      pgo_unlock(&map->lock);
      return 0;
    }
    AirPgoMapFn *grown =
        (AirPgoMapFn *)realloc(map->fns, (size_t)ncap * sizeof *grown);
    if (!grown) {
      pgo_unlock(&map->lock);
      return 0;
    }
    map->fns = grown;
    map->cap = ncap;
  }

  char *ncopy = (char *)malloc(nlen + 1u);
  if (!ncopy) {
    pgo_unlock(&map->lock);
    return 0;
  }
  memcpy(ncopy, name, nlen + 1u);

  uint32_t base = map->total_counters;
  map->total_counters += nb;
  map->pending_count += pending;
  map->fns[map->count++] = (AirPgoMapFn){
      .name = ncopy,
      .cfg_hash = cfg_hash,
      .base_idx = base,
      .nb = nb,
      .pending = pending,
  };
  pgo_unlock(&map->lock);
  *base_idx_out = base;
  return 1;
}

int air_pgo_map_alloc(AirPgoMap *map, const char *name, uint32_t nb,
                      uint64_t cfg_hash, uint32_t *base_idx_out) {
  return pgo_map_alloc(map, name, nb, cfg_hash, base_idx_out, 0);
}

static void pgo_map_finish(AirPgoMap *map, uint32_t base_idx, uint32_t nb,
                           int publish) {
  pgo_lock(&map->lock);
  /* Common case: we are still last. Other callers can reserve while hooks
     and IR work run outside the map lock. Match the actual pending range. */
  for (uint32_t i = map->count; i != 0; --i) {
    AirPgoMapFn *fn = &map->fns[i - 1u];
    if (!fn->pending || fn->base_idx != base_idx || fn->nb != nb) continue;
    map->pending_count--;
    if (publish) {
      fn->pending = 0;
    } else {
      free(fn->name);
      memmove(fn, fn + 1, (size_t)(map->count - i) * sizeof *fn);
      --map->count;
      if (base_idx + nb == map->total_counters) {
        /* Reclaim the tail (including any earlier holes at the tail), never
           change a remaining instruction's allocated counter index. */
        uint32_t end = 0;
        for (uint32_t j = 0; j < map->count; ++j) {
          const AirPgoMapFn *kept = &map->fns[j];
          uint32_t limit = kept->base_idx + kept->nb;
          if (end < limit) end = limit;
        }
        map->total_counters = end;
      }
    }
    break;
  }
  pgo_unlock(&map->lock);
}

int air_pgo_map_serialize(const AirPgoMap *map, uint8_t **buf_out,
                          size_t *size_out) {
  if (!buf_out || !size_out) return 0;
  *buf_out = NULL;
  *size_out = 0;
  if (!map) return 0;

  AirPgoMap *mmap = (AirPgoMap *)(uintptr_t)map;
  pgo_lock(&mmap->lock);
  if (!map->count || map->pending_count) {
    pgo_unlock(&mmap->lock);
    return 0;
  }

  size_t payload_bytes = 0;
  for (uint32_t i = 0; i < map->count; i++) {
    const AirPgoMapFn *fn = &map->fns[i];
    if (!fn->name || !*fn->name) {
      pgo_unlock(&mmap->lock);
      return 0;
    }
    size_t nlen = strlen(fn->name);
    if (nlen > 65535u ||
        payload_bytes > SIZE_MAX - AIR_PGO_MAP_FOOTER_SIZE -
                            AIR_PGO_MAP_ENTRY_HDR_SIZE - nlen) {
      pgo_unlock(&mmap->lock);
      return 0;
    }
    payload_bytes += AIR_PGO_MAP_ENTRY_HDR_SIZE + nlen;
  }

  size_t total_size = payload_bytes + AIR_PGO_MAP_FOOTER_SIZE;
  uint8_t *buf = (uint8_t *)malloc(total_size);
  if (!buf) {
    pgo_unlock(&mmap->lock);
    return 0;
  }

  uint8_t *p = buf;
  for (uint32_t i = 0; i < map->count; i++) {
    const AirPgoMapFn *fn = &map->fns[i];
    uint16_t nlen = (uint16_t)strlen(fn->name);
    put_le64(p + 0, fn->cfg_hash);
    put_le32(p + 8, fn->base_idx);
    put_le32(p + 12, fn->nb);
    put_le16(p + 16, nlen);
    put_le16(p + 18, 0);
    p += AIR_PGO_MAP_ENTRY_HDR_SIZE;
    memcpy(p, fn->name, nlen);
    p += nlen;
  }

  memcpy(p + 0, AIR_PGO_MAP_MAGIC, AIR_PGO_MAP_MAGIC_LEN);
  put_le32(p + 8, map->count);
  put_le32(p + 12, map->total_counters);
  put_le64(p + 16, (uint64_t)payload_bytes);
  put_le64(p + 24, __atomic_load_n(&map->build_id, __ATOMIC_RELAXED));
  pgo_unlock(&mmap->lock);

  *buf_out = buf;
  *size_out = total_size;
  return 1;
}

int air_pgo_map_append_file(const AirPgoMap *map, const char *path,
                            size_t *bytes_written_out) {
  if (bytes_written_out) *bytes_written_out = 0;
  if (!map || !path || !*path) return 0;

  uint8_t *buf = NULL;
  size_t sz = 0;
  if (!air_pgo_map_serialize(map, &buf, &sz)) return 0;

  FILE *fp = fopen(path, "ab");
  if (!fp) {
    free(buf);
    return 0;
  }
  int ok = fwrite(buf, 1, sz, fp) == sz && fflush(fp) == 0;
  if (fclose(fp) != 0) ok = 0;
  free(buf);
  if (ok && bytes_written_out) *bytes_written_out = sz;
  return ok;
}

int air_pgo_map_deserialize(AirPgoMap *map, const void *image, size_t size) {
  if (!map || !image || size < AIR_PGO_MAP_FOOTER_SIZE) return 0;
  const unsigned char *base = (const unsigned char *)image;
  const unsigned char *f = base + (size - AIR_PGO_MAP_FOOTER_SIZE);
  if (memcmp(f, AIR_PGO_MAP_MAGIC, AIR_PGO_MAP_MAGIC_LEN) != 0 &&
      memcmp(f, AIR_PGO_MAP_MAGIC_LEGACY, AIR_PGO_MAP_MAGIC_LEN) != 0)
    return 0;

  uint32_t nfuncs = get_le32(f + 8);
  uint32_t total_cnt = get_le32(f + 12);
  uint64_t payload_bytes = get_le64(f + 16);
  uint64_t build_id = get_le64(f + 24);

  pgo_lock(&map->lock);
  uint32_t limit = map->max_counters ? map->max_counters : UINT32_MAX;
  pgo_unlock(&map->lock);

  if (!nfuncs || total_cnt > limit ||
      payload_bytes > (uint64_t)(size - AIR_PGO_MAP_FOOTER_SIZE) ||
      (uint64_t)nfuncs > payload_bytes / AIR_PGO_MAP_ENTRY_HDR_SIZE)
    return 0;

  const unsigned char *p = f - (size_t)payload_bytes;
  const unsigned char *end = f;

  AirPgoMapFn *fns = (AirPgoMapFn *)calloc(nfuncs, sizeof *fns);
  if (!fns) return 0;

  uint32_t loaded = 0;
  for (uint32_t i = 0; i < nfuncs; i++) {
    if ((size_t)(end - p) < AIR_PGO_MAP_ENTRY_HDR_SIZE) goto fail;
    uint64_t cfg_hash = get_le64(p + 0);
    uint32_t base_idx = get_le32(p + 8);
    uint32_t nb = get_le32(p + 12);
    uint16_t nlen = get_le16(p + 16);
    p += AIR_PGO_MAP_ENTRY_HDR_SIZE;
    if (!nb || nb > AIR_MAX_BLOCKS || !nlen ||
        base_idx > total_cnt || nb > total_cnt - base_idx ||
        (size_t)(end - p) < nlen || memchr(p, '\0', nlen) != NULL)
      goto fail;

    char *name = (char *)malloc((size_t)nlen + 1u);
    if (!name) goto fail;
    memcpy(name, p, nlen);
    name[nlen] = '\0';
    p += nlen;

    fns[loaded++] = (AirPgoMapFn){
        .name = name,
        .cfg_hash = cfg_hash,
        .base_idx = base_idx,
        .nb = nb,
    };
  }
  if (p != end) goto fail;

  pgo_lock(&map->lock);
  if (map->pending_count) {
    pgo_unlock(&map->lock);
    goto fail;
  }
  for (uint32_t i = 0; i < map->count; i++)
    free(map->fns[i].name);
  free(map->fns);
  map->fns = fns;
  map->count = loaded;
  map->cap = nfuncs;
  map->total_counters = total_cnt;
  __atomic_store_n(&map->build_id, build_id, __ATOMIC_RELEASE);
  pgo_unlock(&map->lock);
  return 1;

fail:
  for (uint32_t i = 0; i < loaded; i++) free(fns[i].name);
  free(fns);
  return 0;
}

void air_pgo_session_init(AirPgoSession *sess, uint64_t *counters,
                          uint32_t max_counters) {
  if (!sess) return;
  memset(sess, 0, sizeof *sess);
  air_pgo_map_init(&sess->map, max_counters);
  sess->counters = counters;
  sess->counter_cap = counters ? (max_counters ? max_counters : UINT32_MAX) : 0u;
  if (counters && max_counters) sess->map.counter_limit = max_counters;
  air_pgo_profile_init(&sess->use_prof);
}

void air_pgo_session_free(AirPgoSession *sess) {
  if (!sess) return;
  air_pgo_map_free(&sess->map);
  if (sess->owns_counters) free(sess->counters);
  air_pgo_profile_free(&sess->use_prof);
  free(sess->use_path);
  memset(sess, 0, sizeof *sess);
}

void air_pgo_session_set_build_id(AirPgoSession *sess, uint64_t build_id) {
  if (!sess) return;
  __atomic_store_n(&sess->build_id, build_id, __ATOMIC_RELEASE);
  air_pgo_map_set_build_id(&sess->map, build_id);
}

int air_pgo_session_bind_counters(AirPgoSession *sess, uint64_t *counters,
                                  uint32_t counter_cap) {
  if (!sess) return 0;
  if (sess->owns_counters) {
    free(sess->counters);
    sess->owns_counters = 0;
  }
  sess->counters = counters;
  sess->counter_cap = counters ? counter_cap : 0u;
  sess->map.counter_limit = counters ? counter_cap : 0u;
  return 1;
}

int air_pgo_session_alloc_counters(AirPgoSession *sess) {
  if (!sess) return 0;
  pgo_lock(&sess->map.lock);
  uint32_t total = sess->map.total_counters;
  pgo_unlock(&sess->map.lock);
  size_t alloc_n = total ? (size_t)total : 1u;
  if (alloc_n > SIZE_MAX / sizeof(uint64_t)) return 0;
  uint64_t *buf = (uint64_t *)calloc(alloc_n, sizeof *buf);
  if (!buf) return 0;
  if (sess->owns_counters) free(sess->counters);
  sess->counters = buf;
  sess->counter_cap = total;
  sess->owns_counters = 1;
  /* Reserve no more slots than this buffer holds (the one-entry minimum is
   * a real slot, so an empty map still admits a single counter). */
  sess->map.counter_limit = total ? total : 1u;
  return 1;
}

int air_pgo_session_set_use_path(AirPgoSession *sess, const char *path) {
  if (!sess) return 0;
  char *copy = NULL;
  if (path && *path) {
    size_t len = strlen(path);
    copy = (char *)malloc(len + 1u);
    if (!copy) return 0;
    memcpy(copy, path, len + 1u);
  }
  pgo_lock(&sess->use_lock);
  free(sess->use_path);
  sess->use_path = copy;
  __atomic_store_n(&sess->use_loaded, 0, __ATOMIC_RELEASE);
  sess->use_has_data = 0;
  /* Detach the lazy profile under its own lock: attach() walks entries/ht
   * while holding it, so freeing them with only use_lock held is a UAF. */
  pgo_lock(&sess->use_prof.lock);
  AirPgoEntry *old_entries = sess->use_prof.entries;
  unsigned old_count = sess->use_prof.count;
  unsigned *old_ht = sess->use_prof.ht;
  sess->use_prof.entries = NULL;
  sess->use_prof.count = 0;
  sess->use_prof.cap = 0;
  sess->use_prof.total_execs = 0;
  sess->use_prof.build_id = 0;
  sess->use_prof.ht = NULL;
  sess->use_prof.ht_cap = 0;
  pgo_unlock(&sess->use_prof.lock);
  pgo_unlock(&sess->use_lock);
  pgo_entries_free(old_entries, old_count);
  free(old_ht);
  return 1;
}

AirPgoProfile *air_pgo_session_use_profile(AirPgoSession *sess) {
  if (!sess) return NULL;
  if (__atomic_load_n(&sess->use_loaded, __ATOMIC_ACQUIRE)) {
    pgo_lock(&sess->use_lock);
    int has_data = sess->use_has_data;
    pgo_unlock(&sess->use_lock);
    return has_data ? &sess->use_prof : NULL;
  }

  pgo_lock(&sess->use_lock);
  if (!sess->use_loaded) {
    if (sess->use_path && *sess->use_path &&
        air_pgo_profile_load(&sess->use_prof, sess->use_path))
      sess->use_has_data = 1;
    __atomic_store_n(&sess->use_loaded, 1, __ATOMIC_RELEASE);
  }
  int has_data = sess->use_has_data;
  pgo_unlock(&sess->use_lock);
  return has_data ? &sess->use_prof : NULL;
}

int air_pgo_session_attach(AirPgoSession *sess, AirFunction *f,
                           const char *name, AirPgoHints *hints_out) {
  if (!sess || !f || !name || !*name || !f->nb || !hints_out) return 0;
  AirPgoProfile *prof = air_pgo_session_use_profile(sess);
  if (!prof) {
    __atomic_fetch_add(&sess->stat_missed, 1u, __ATOMIC_RELAXED);
    return 0;
  }
  uint64_t want_id = __atomic_load_n(&sess->build_id, __ATOMIC_ACQUIRE);
  uint64_t have_id;
  {
    AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)prof;
    pgo_lock(&mprof->lock);
    have_id = prof->build_id;
    pgo_unlock(&mprof->lock);
  }
  /* A profile trained for a different build configuration (or one with no
   * identity at all when this build has one) is rejected, not silently
   * applied function by function. */
  if (want_id && want_id != have_id) {
    __atomic_fetch_add(&sess->stat_missed, 1u, __ATOMIC_RELAXED);
    return 0;
  }
  if (air_pgo_attach(f, prof, name, hints_out)) {
    __atomic_fetch_add(&sess->stat_matched, 1u, __ATOMIC_RELAXED);
    if (hints_out->block_counts && hints_out->block_counts[0] > 0)
      __atomic_fetch_add(&sess->stat_hot, 1u, __ATOMIC_RELAXED);
    else
      __atomic_fetch_add(&sess->stat_cold, 1u, __ATOMIC_RELAXED);
    return 1;
  }
  __atomic_fetch_add(&sess->stat_missed, 1u, __ATOMIC_RELAXED);
  return 0;
}

void air_pgo_session_use_stats(const AirPgoSession *sess, AirPgoUseStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!sess) return;
  out->matched = __atomic_load_n(&sess->stat_matched, __ATOMIC_RELAXED);
  out->hot = __atomic_load_n(&sess->stat_hot, __ATOMIC_RELAXED);
  out->cold = __atomic_load_n(&sess->stat_cold, __ATOMIC_RELAXED);
  out->missed = __atomic_load_n(&sess->stat_missed, __ATOMIC_RELAXED);
  if (__atomic_load_n(&sess->use_loaded, __ATOMIC_ACQUIRE)) {
    AirPgoSession *msess = (AirPgoSession *)(uintptr_t)sess;
    pgo_lock(&msess->use_lock);
    int has_data = msess->use_has_data;
    pgo_unlock(&msess->use_lock);
    if (has_data) {
      AirPgoProfile *mprof = (AirPgoProfile *)(uintptr_t)&sess->use_prof;
      pgo_lock(&mprof->lock);
      out->total_execs = mprof->total_execs;
      pgo_unlock(&mprof->lock);
    }
  }
}

int air_pgo_session_flush(AirPgoSession *sess, const char *gen_path,
                          AirPgoFlushStats *stats_out) {
  if (stats_out) memset(stats_out, 0, sizeof *stats_out);
  if (!sess || !gen_path || !*gen_path || !sess->counters ||
      ((uintptr_t)sess->counters & 7u)) return 0;

  pgo_lock(&sess->map.lock);
  if (!sess->map.count || sess->map.pending_count) {
    pgo_unlock(&sess->map.lock);
    return 0;
  }
  if (__atomic_exchange_n(&sess->flushed, 1u, __ATOMIC_ACQ_REL) != 0u) {
    pgo_unlock(&sess->map.lock);
    return 0;
  }

  AirPgoProfile run_prof;
  air_pgo_profile_init(&run_prof);
  run_prof.build_id = __atomic_load_n(&sess->build_id, __ATOMIC_ACQUIRE);

  uint32_t executed_fns = 0;
  uint32_t total_fns = sess->map.count;
  uint64_t run_execs = 0;
  int snapshot_ok = 1;
  uint64_t small_snapshot[64];
  uint64_t *large_snapshot = NULL;
  size_t large_cap = 0;

  for (uint32_t i = 0; i < total_fns; i++) {
    const AirPgoMapFn *mf = &sess->map.fns[i];
    if (!mf->nb || mf->nb > AIR_MAX_BLOCKS ||
        mf->base_idx > sess->counter_cap ||
        mf->nb > sess->counter_cap - mf->base_idx) {
      snapshot_ok = 0;
      break;
    }

    uint64_t *snapshot = small_snapshot;
    if (mf->nb > sizeof small_snapshot / sizeof small_snapshot[0]) {
      if (mf->nb > large_cap) {
        uint64_t *grown = (uint64_t *)realloc(
            large_snapshot, (size_t)mf->nb * sizeof *grown);
        if (!grown) {
          snapshot_ok = 0;
          break;
        }
        large_snapshot = grown;
        large_cap = mf->nb;
      }
      snapshot = large_snapshot;
    }

    /* The map lock does not stop generated atomic writers. Sample each
     * counter once and use that same value for both the totals and the
     * profile copy. This is not a stop-the-world snapshot. */
    uint64_t fn_sum = 0;
    for (uint32_t k = 0; k < mf->nb; k++) {
      snapshot[k] = __atomic_load_n(&sess->counters[mf->base_idx + k],
                                    __ATOMIC_RELAXED);
      fn_sum = sat_add_u64(fn_sum, snapshot[k]);
    }
    if (fn_sum > 0) executed_fns++;
    run_execs = sat_add_u64(run_execs, fn_sum);

    if (!air_pgo_profile_add_ex(&run_prof, mf->name, mf->cfg_hash,
                                snapshot, mf->nb, NULL)) {
      snapshot_ok = 0;
      break;
    }
  }
  free(large_snapshot);
  pgo_unlock(&sess->map.lock);

  int ok = snapshot_ok && air_pgo_profile_merge_save(&run_prof, gen_path);
  /* The claim above is one-shot only for a successful save: merge_save is an
   * atomic rename, so on failure nothing was persisted and a retry is safe. */
  if (!ok) __atomic_store_n(&sess->flushed, 0u, __ATOMIC_RELEASE);
  if (stats_out) {
    stats_out->executed_fns = executed_fns;
    stats_out->total_fns = total_fns;
    stats_out->run_execs = run_execs;
  }
  air_pgo_profile_free(&run_prof);
  return ok;
}

unsigned air_pgo_emit_counter_ptr(void *ctx, AirFunction *f,
                                  unsigned block_idx) {
  const AirPgoCounterPtrCtx *pc = (const AirPgoCounterPtrCtx *)ctx;
  if (!pc || pc->data_idx < 0 || !f || !f->block || block_idx >= f->nb)
    return UINT32_MAX;
  int line = air_block_line(f, block_idx);
  unsigned v_slot = air_pgo_emit_value(f, (AirValue){
      .op = AIR_DATA_ADDR,
      .type = AIR_I64,
      .aux = pc->data_idx,
      .line = line,
  });
  if (v_slot == UINT32_MAX) return UINT32_MAX;
  unsigned v_base = air_pgo_emit_value(f, (AirValue){
      .op = AIR_LOAD,
      .type = AIR_I64,
      .a = v_slot,
      .aux = 8,
      .line = line,
  });
  if (v_base == UINT32_MAX) return UINT32_MAX;
  if (block_idx == 0) return v_base;
  unsigned v_off = air_pgo_emit_value(f, (AirValue){
      .op = AIR_IMM,
      .type = AIR_I64,
      .imm = (uint64_t)block_idx * 8u,
      .line = line,
  });
  if (v_off == UINT32_MAX) return UINT32_MAX;
  return air_pgo_emit_value(f, (AirValue){
      .op = AIR_ADD,
      .type = AIR_I64,
      .a = v_base,
      .b = v_off,
      .line = line,
  });
}

int air_pgo_instrument_fn(
    AirFunction *f, AirPgoMap *map, const char *fn_name,
    uint64_t cfg_hash, int has_cfg_hash,
    AirAllocation *alloc, AirOptimizerScratch *opt_scratch,
    AirPgoReserveSlotFn reserve_slot,
    unsigned (*emit_counter_ptr)(void *ctx, AirFunction *f,
                                 unsigned block_idx),
    void *ctx) {
  if (!f || !map || !fn_name || !*fn_name || (!reserve_slot && !emit_counter_ptr))
    return 0;
  if (!f->nb || f->nb > AIR_PGO_MAX_INSTRUMENT_BLOCKS || f->nasms || f->npins)
    return 0;
  if (f->nv > AIR_MAX_VALUES || f->nb > (AIR_MAX_VALUES - f->nv) / 8u)
    return 0;

  uint64_t hash = has_cfg_hash
                      ? cfg_hash
                      : air_pgo_fn_fingerprint(
                            f, fn_name,
                            __atomic_load_n(&map->build_id, __ATOMIC_ACQUIRE));
  uint32_t nb = f->nb;
  uint32_t base_idx = 0;
  if (!pgo_map_alloc(map, fn_name, nb, hash, &base_idx, 1)) return 0;

  int data_idx = -1;
  if (reserve_slot && !reserve_slot(ctx, base_idx, nb, &data_idx)) {
    pgo_map_finish(map, base_idx, nb, 0);
    return 0;
  }

  int inst_ok = 0;
  if (emit_counter_ptr) {
    inst_ok = pgo_instrument_cb(f, emit_counter_ptr, ctx, alloc, opt_scratch, 1);
  } else if (data_idx >= 0) {
    AirPgoCounterPtrCtx pctx = {.data_idx = data_idx};
    inst_ok = pgo_instrument_cb(f, air_pgo_emit_counter_ptr, &pctx,
                              alloc, opt_scratch, 1);
  }
  pgo_map_finish(map, base_idx, nb, inst_ok);
  return inst_ok;
}
