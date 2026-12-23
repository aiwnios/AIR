/* Minimal WASI preview1 filesystem shim for Emscripten STANDALONE_WASM.
 *
 * Emscripten's libstandalonewasm stubs out __syscall_openat and stat syscalls
 * as weak symbols returning -EPERM / -ENOSYS. Overriding them here with direct
 * wasi_snapshot_preview1 calls enables standard C stdio (fopen/fread/fwrite/
 * fstat/stat/access) over preopened WASI directories without importing any
 * non-WASI host functions.
 */
#if defined(__EMSCRIPTEN__)

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wasi/api.h>
#include <wasi/wasi-helpers.h>

enum { WASI_MAX_PREOPENS = 32, WASI_PATH_BUF = 4096 };

typedef struct {
  __wasi_fd_t fd;
  char prefix[WASI_PATH_BUF];
  size_t prefix_len;
} WasiPreopen;

static WasiPreopen g_preopens[WASI_MAX_PREOPENS];
static size_t g_preopen_count;
static bool g_preopens_initialized;

static int wasi_to_neg_errno(__wasi_errno_t err) {
  switch (err) {
    case __WASI_ERRNO_SUCCESS: return 0;
    case __WASI_ERRNO_ACCES: return -EACCES;
    case __WASI_ERRNO_AGAIN: return -EAGAIN;
    case __WASI_ERRNO_BADF: return -EBADF;
    case __WASI_ERRNO_BUSY: return -EBUSY;
    case __WASI_ERRNO_EXIST: return -EEXIST;
    case __WASI_ERRNO_FAULT: return -EFAULT;
    case __WASI_ERRNO_FBIG: return -EFBIG;
    case __WASI_ERRNO_INTR: return -EINTR;
    case __WASI_ERRNO_INVAL: return -EINVAL;
    case __WASI_ERRNO_IO: return -EIO;
    case __WASI_ERRNO_ISDIR: return -EISDIR;
    case __WASI_ERRNO_LOOP: return -ELOOP;
    case __WASI_ERRNO_MFILE: return -EMFILE;
    case __WASI_ERRNO_NAMETOOLONG: return -ENAMETOOLONG;
    case __WASI_ERRNO_NFILE: return -ENFILE;
    case __WASI_ERRNO_NOENT: return -ENOENT;
    case __WASI_ERRNO_NOMEM: return -ENOMEM;
    case __WASI_ERRNO_NOSPC: return -ENOSPC;
    case __WASI_ERRNO_NOSYS: return -ENOSYS;
    case __WASI_ERRNO_NOTDIR: return -ENOTDIR;
    case __WASI_ERRNO_NOTEMPTY: return -ENOTEMPTY;
    case __WASI_ERRNO_NOTSUP: return -ENOTSUP;
    case __WASI_ERRNO_PERM: return -EPERM;
    case __WASI_ERRNO_PIPE: return -EPIPE;
    case __WASI_ERRNO_ROFS: return -EROFS;
    case __WASI_ERRNO_SPIPE: return -ESPIPE;
    case __WASI_ERRNO_NOTCAPABLE: return -EACCES;
    default: return -EIO;
  }
}

static void init_preopens(void) {
  if (g_preopens_initialized) return;
  g_preopens_initialized = true;
  for (__wasi_fd_t fd = 3; g_preopen_count < WASI_MAX_PREOPENS; ++fd) {
    __wasi_prestat_t prestat;
    __wasi_errno_t err = __wasi_fd_prestat_get(fd, &prestat);
    if (err == __WASI_ERRNO_BADF) break;
    if (err != __WASI_ERRNO_SUCCESS) continue;
    if (prestat.pr_type != __WASI_PREOPENTYPE_DIR) continue;
    size_t len = prestat.u.dir.pr_name_len;
    if (len >= WASI_PATH_BUF) continue;
    WasiPreopen *entry = &g_preopens[g_preopen_count];
    err = __wasi_fd_prestat_dir_name(fd, (uint8_t *)entry->prefix, len);
    if (err != __WASI_ERRNO_SUCCESS) continue;
    entry->prefix[len] = '\0';
    /* Strip trailing slashes except for root "/". */
    while (len > 1 && entry->prefix[len - 1] == '/') {
      entry->prefix[--len] = '\0';
    }
    /* Strip leading "./" for relative preopens unless it is literally ".". */
    if (len > 2 && entry->prefix[0] == '.' && entry->prefix[1] == '/') {
      memmove(entry->prefix, entry->prefix + 2, len - 1);
      len -= 2;
    }
    entry->fd = fd;
    entry->prefix_len = len;
    ++g_preopen_count;
  }
}

static bool resolve_path(int dirfd, const char *path, __wasi_fd_t *out_fd,
                         const char **out_rel) {
  if (!path || !*path) return false;
  if (dirfd != AT_FDCWD && path[0] != '/') {
    *out_fd = (__wasi_fd_t)dirfd;
    *out_rel = path;
    return true;
  }
  init_preopens();

  const WasiPreopen *best = NULL;
  const char *best_rel = NULL;

  for (size_t i = 0; i < g_preopen_count; ++i) {
    const WasiPreopen *p = &g_preopens[i];
    const char *rel = NULL;
    if (path[0] == '/') {
      if (p->prefix[0] != '/') continue;
      if (p->prefix_len == 1 && p->prefix[0] == '/') {
        rel = path + 1;
        while (*rel == '/') ++rel;
        if (!*rel) rel = ".";
      } else if (!strncmp(path, p->prefix, p->prefix_len)) {
        char next = path[p->prefix_len];
        if (next == '\0') {
          rel = ".";
        } else if (next == '/') {
          rel = path + p->prefix_len + 1;
          while (*rel == '/') ++rel;
          if (!*rel) rel = ".";
        }
      }
    } else {
      if (!strcmp(p->prefix, ".") || !strcmp(p->prefix, "")) {
        rel = path;
      } else if (p->prefix[0] != '/' && !strncmp(path, p->prefix, p->prefix_len)) {
        char next = path[p->prefix_len];
        if (next == '\0') {
          rel = ".";
        } else if (next == '/') {
          rel = path + p->prefix_len + 1;
          while (*rel == '/') ++rel;
          if (!*rel) rel = ".";
        }
      }
    }
    if (rel && (!best || p->prefix_len > best->prefix_len)) {
      best = p;
      best_rel = rel;
    }
  }

  if (!best) return false;
  *out_fd = best->fd;
  *out_rel = best_rel;
  return true;
}

static void fill_stat_from_wasi(struct stat *st, const __wasi_filestat_t *fst) {
  memset(st, 0, sizeof(*st));
  st->st_dev = (dev_t)fst->dev;
  st->st_ino = (ino_t)fst->ino;
  st->st_nlink = (nlink_t)fst->nlink;
  st->st_size = (off_t)fst->size;
  st->st_blksize = 4096;
  st->st_blocks = (blkcnt_t)((fst->size + 511) / 512);
  st->st_atim = __wasi_timestamp_to_timespec(fst->atim);
  st->st_mtim = __wasi_timestamp_to_timespec(fst->mtim);
  st->st_ctim = __wasi_timestamp_to_timespec(fst->ctim);
  switch (fst->filetype) {
    case __WASI_FILETYPE_REGULAR_FILE:
      st->st_mode = S_IFREG | 0644;
      break;
    case __WASI_FILETYPE_DIRECTORY:
      st->st_mode = S_IFDIR | 0755;
      break;
    case __WASI_FILETYPE_CHARACTER_DEVICE:
      st->st_mode = S_IFCHR | 0666;
      break;
    case __WASI_FILETYPE_BLOCK_DEVICE:
      st->st_mode = S_IFBLK | 0666;
      break;
    case __WASI_FILETYPE_SYMBOLIC_LINK:
      st->st_mode = S_IFLNK | 0777;
      break;
    default:
      st->st_mode = 0644;
      break;
  }
}

int __syscall_openat(int dirfd, const char *path, int flags, ...) {
  if (!path) return -EFAULT;
  if (!strcmp(path, "/dev/stdin")) return STDIN_FILENO;
  if (!strcmp(path, "/dev/stdout")) return STDOUT_FILENO;
  if (!strcmp(path, "/dev/stderr")) return STDERR_FILENO;

  __wasi_fd_t base_fd;
  const char *rel = NULL;
  if (!resolve_path(dirfd, path, &base_fd, &rel)) return -ENOENT;

  __wasi_lookupflags_t lookup_flags =
      (flags & O_NOFOLLOW) ? 0 : __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW;
  __wasi_oflags_t oflags = 0;
  if (flags & O_CREAT) oflags |= __WASI_OFLAGS_CREAT;
  if (flags & O_DIRECTORY) oflags |= __WASI_OFLAGS_DIRECTORY;
  if (flags & O_EXCL) oflags |= __WASI_OFLAGS_EXCL;
  if (flags & O_TRUNC) oflags |= __WASI_OFLAGS_TRUNC;

  __wasi_fdflags_t fdflags = 0;
  if (flags & O_APPEND) fdflags |= __WASI_FDFLAGS_APPEND;
  if (flags & O_DSYNC) fdflags |= __WASI_FDFLAGS_DSYNC;
  if (flags & O_NONBLOCK) fdflags |= __WASI_FDFLAGS_NONBLOCK;
  if (flags & O_SYNC) fdflags |= __WASI_FDFLAGS_SYNC;

  int accmode = flags & O_ACCMODE;
  bool want_read = (accmode == O_RDONLY || accmode == O_RDWR);
  bool want_write = (accmode == O_WRONLY || accmode == O_RDWR);

  __wasi_rights_t base_rights =
      __WASI_RIGHTS_FD_SEEK | __WASI_RIGHTS_FD_TELL |
      __WASI_RIGHTS_FD_FILESTAT_GET | __WASI_RIGHTS_FD_FDSTAT_SET_FLAGS;
  if (want_read) {
    base_rights |= __WASI_RIGHTS_FD_READ | __WASI_RIGHTS_FD_ADVISE;
  }
  if (want_write) {
    base_rights |= __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_FD_SYNC |
                   __WASI_RIGHTS_FD_FILESTAT_SET_SIZE;
  }
  if (flags & O_DIRECTORY) {
    base_rights |= __WASI_RIGHTS_FD_READDIR | __WASI_RIGHTS_PATH_OPEN |
                   __WASI_RIGHTS_PATH_FILESTAT_GET;
  }

  __wasi_fd_t opened = 0;
  __wasi_errno_t err = __wasi_path_open(
      base_fd, lookup_flags, rel, strlen(rel), oflags, base_rights, base_rights,
      fdflags, &opened);
  if (err != __WASI_ERRNO_SUCCESS) return wasi_to_neg_errno(err);
  return (int)opened;
}

int __syscall_fstat64(int fd, struct stat *buf) {
  if (!buf) return -EFAULT;
  __wasi_filestat_t fst;
  __wasi_errno_t err = __wasi_fd_filestat_get((__wasi_fd_t)fd, &fst);
  if (err != __WASI_ERRNO_SUCCESS) return wasi_to_neg_errno(err);
  fill_stat_from_wasi(buf, &fst);
  return 0;
}

int __syscall_newfstatat(int dirfd, const char *path, struct stat *buf, int flags) {
  if (!path || !buf) return -EFAULT;
  if ((flags & AT_EMPTY_PATH) && !*path) {
    return __syscall_fstat64(dirfd, buf);
  }
  __wasi_fd_t base_fd;
  const char *rel = NULL;
  if (!resolve_path(dirfd, path, &base_fd, &rel)) return -ENOENT;
  __wasi_lookupflags_t lflags =
      (flags & AT_SYMLINK_NOFOLLOW) ? 0 : __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW;
  __wasi_filestat_t fst;
  __wasi_errno_t err =
      __wasi_path_filestat_get(base_fd, lflags, rel, strlen(rel), &fst);
  if (err != __WASI_ERRNO_SUCCESS) return wasi_to_neg_errno(err);
  fill_stat_from_wasi(buf, &fst);
  return 0;
}

int __syscall_stat64(const char *path, struct stat *buf) {
  return __syscall_newfstatat(AT_FDCWD, path, buf, 0);
}

int __syscall_lstat64(const char *path, struct stat *buf) {
  return __syscall_newfstatat(AT_FDCWD, path, buf, AT_SYMLINK_NOFOLLOW);
}

int __syscall_faccessat(int dirfd, const char *path, int amode, int flags) {
  (void)amode;
  struct stat st;
  return __syscall_newfstatat(dirfd, path, &st, flags);
}

int __syscall_unlinkat(int dirfd, const char *path, int flags) {
  if (!path) return -EFAULT;
  __wasi_fd_t base_fd;
  const char *rel = NULL;
  if (!resolve_path(dirfd, path, &base_fd, &rel)) return -ENOENT;
  __wasi_errno_t err = (flags & AT_REMOVEDIR)
                           ? __wasi_path_remove_directory(base_fd, rel, strlen(rel))
                           : __wasi_path_unlink_file(base_fd, rel, strlen(rel));
  return wasi_to_neg_errno(err);
}

int __syscall_getcwd(char *buf, size_t size) {
  if (!buf || size < 2) return -ERANGE;
  buf[0] = '/';
  buf[1] = '\0';
  return 2;
}

#endif /* __EMSCRIPTEN__ */
