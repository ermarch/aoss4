/*
 *  OSS v4 -> ALSA compatibility layer: LD_PRELOAD interposer
 *
 *  Intercepts open()/close()/read()/write()/ioctl()/fcntl()/mmap()/poll()/
 *  select() and friends for OSS device nodes (/dev/dsp*, /dev/mixer*,
 *  /dev/midi*, /dev/oss/...) and forwards them to the ALSA based emulation
 *  in libalsatoss4.  Every emulated descriptor is backed by a real /dev/null
 *  descriptor so that it occupies an fd slot and survives fork()/exec().
 *
 *  Based on alsa-oss (Abramo Bagnara, Jaroslav Kysela); GPL v2 or later.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

/* ---- real libc entry points -------------------------------------------- */
static int (*_open)(const char *, int, ...);
static int (*_open64)(const char *, int, ...);
static int (*_close)(int);
static ssize_t (*_write)(int, const void *, size_t);
static ssize_t (*_read)(int, void *, size_t);
static int (*_ioctl)(int, unsigned long, ...);
static int (*_fcntl)(int, int, ...);
static void *(*_mmap)(void *, size_t, int, int, int, off_t);
static void *(*_mmap64)(void *, size_t, int, int, int, off_t);
static int (*_munmap)(void *, size_t);
static int (*_poll)(struct pollfd *, nfds_t, int);
static int (*_select)(int, fd_set *, fd_set *, fd_set *, struct timeval *);
static int (*_access)(const char *, int);
static int (*_dup)(int);
static int (*_dup2)(int, int);
static int (*_dup3)(int, int, int);
static FILE *(*_fopen)(const char *, const char *);
static FILE *(*_fopen64)(const char *, const char *);

/* ---- class operations --------------------------------------------------- */
typedef struct {
  int (*close)(int fd);
  ssize_t (*write)(int fd, const void *buf, size_t n);
  ssize_t (*read)(int fd, void *buf, size_t n);
  int (*ioctl)(int fd, unsigned long cmd, void *arg);
  int (*nonblock)(int fd, int nonblock);
  void *(*mmap)(void *, size_t, int, int, int, off_t);
  int (*munmap)(int fd, void *, size_t);
  int (*poll_fds)(int fd);
  int (*poll_prepare)(int fd, int events, struct pollfd *ufds);
  int (*poll_result)(int fd, struct pollfd *ufds);
} ops_t;

static ssize_t bad_write(int fd ATTRIBUTE_UNUSED,
                         const void *b ATTRIBUTE_UNUSED,
                         size_t n ATTRIBUTE_UNUSED) {
  errno = EBADF;
  return -1;
}
static ssize_t bad_read(int fd ATTRIBUTE_UNUSED, void *b ATTRIBUTE_UNUSED,
                        size_t n ATTRIBUTE_UNUSED) {
  errno = EBADF;
  return -1;
}
static void *bad_mmap(void *a ATTRIBUTE_UNUSED, size_t l ATTRIBUTE_UNUSED,
                      int p ATTRIBUTE_UNUSED, int f ATTRIBUTE_UNUSED,
                      int fd ATTRIBUTE_UNUSED, off_t o ATTRIBUTE_UNUSED) {
  errno = ENODEV;
  return MAP_FAILED;
}
static int bad_munmap(int fd ATTRIBUTE_UNUSED, void *a ATTRIBUTE_UNUSED,
                      size_t l ATTRIBUTE_UNUSED) {
  errno = EINVAL;
  return -1;
}
static int no_nonblock(int fd ATTRIBUTE_UNUSED, int nb ATTRIBUTE_UNUSED) {
  return 0;
}

static const ops_t ops[OSS4_CLASS_COUNT] = {
    [OSS4_CLASS_PCM] =
        {
            .close = lib_oss_pcm_close,
            .write = lib_oss_pcm_write,
            .read = lib_oss_pcm_read,
            .ioctl = lib_oss_pcm_ioctl,
            .nonblock = lib_oss_pcm_nonblock,
            .mmap = lib_oss_pcm_mmap,
            .munmap = lib_oss_pcm_munmap,
            .poll_fds = lib_oss_pcm_poll_fds,
            .poll_prepare = lib_oss_pcm_poll_prepare,
            .poll_result = lib_oss_pcm_poll_result,
        },
    [OSS4_CLASS_MIXER] =
        {
            .close = lib_oss_mixer_close,
            .write = bad_write,
            .read = bad_read,
            .ioctl = lib_oss_mixer_ioctl,
            .nonblock = no_nonblock,
            .mmap = bad_mmap,
            .munmap = bad_munmap,
        },
    [OSS4_CLASS_MIDI] =
        {
            .close = lib_oss_midi_close,
            .write = lib_oss_midi_write,
            .read = lib_oss_midi_read,
            .ioctl = lib_oss_midi_ioctl,
            .nonblock = lib_oss_midi_nonblock,
            .mmap = bad_mmap,
            .munmap = bad_munmap,
            .poll_fds = lib_oss_midi_poll_fds,
            .poll_prepare = lib_oss_midi_poll_prepare,
            .poll_result = lib_oss_midi_poll_result,
        },
};

/* ---- emulated fd table -------------------------------------------------- */
typedef struct {
  oss4_class_t cls;
  int oflags;
  void *mmap_area;
} xfd_t;

static pthread_mutex_t tab_lock = PTHREAD_MUTEX_INITIALIZER;
static xfd_t **fds;
static int fds_cap;

static xfd_t *tab_get(int fd) {
  xfd_t *x = NULL;
  if (fd < 0)
    return NULL;
  pthread_mutex_lock(&tab_lock);
  if (fd < fds_cap)
    x = fds[fd];
  pthread_mutex_unlock(&tab_lock);
  return x;
}

static xfd_t *tab_take(int fd) {
  xfd_t *x = NULL;
  if (fd < 0)
    return NULL;
  pthread_mutex_lock(&tab_lock);
  if (fd < fds_cap) {
    x = fds[fd];
    fds[fd] = NULL;
  }
  pthread_mutex_unlock(&tab_lock);
  return x;
}

static int tab_put(int fd, xfd_t *x) {
  int rc = 0;
  pthread_mutex_lock(&tab_lock);
  if (fd >= fds_cap) {
    int ncap = fd + 64;
    xfd_t **n = realloc(fds, (size_t)ncap * sizeof(*n));
    if (!n) {
      rc = -1;
    } else {
      memset(n + fds_cap, 0, (size_t)(ncap - fds_cap) * sizeof(*n));
      fds = n;
      fds_cap = ncap;
    }
  }
  if (!rc)
    fds[fd] = x;
  pthread_mutex_unlock(&tab_lock);
  return rc;
}

static int tab_find_mmap(void *addr) {
  int fd, found = -1;
  pthread_mutex_lock(&tab_lock);
  for (fd = 0; fd < fds_cap; fd++)
    if (fds[fd] && fds[fd]->mmap_area == addr) {
      found = fd;
      fds[fd]->mmap_area = NULL;
      break;
    }
  pthread_mutex_unlock(&tab_lock);
  return found;
}

/* ---- initialisation ------------------------------------------------------ */
static pthread_once_t init_once = PTHREAD_ONCE_INIT;

#define RESOLVE(var, name)                                                     \
  do {                                                                         \
    *(void **)&var = dlsym(RTLD_NEXT, name);                                   \
  } while (0)

static void do_init(void) {
  RESOLVE(_open, "open");
  RESOLVE(_open64, "open64");
  RESOLVE(_close, "close");
  RESOLVE(_write, "write");
  RESOLVE(_read, "read");
  RESOLVE(_ioctl, "ioctl");
  RESOLVE(_fcntl, "fcntl");
  RESOLVE(_mmap, "mmap");
  RESOLVE(_mmap64, "mmap64");
  RESOLVE(_munmap, "munmap");
  RESOLVE(_poll, "poll");
  RESOLVE(_select, "select");
  RESOLVE(_dup, "dup");
  RESOLVE(_dup2, "dup2");
  RESOLVE(_dup3, "dup3");
  RESOLVE(_access, "access");
  RESOLVE(_fopen, "fopen");
  RESOLVE(_fopen64, "fopen64");
  if (!_open64)
    _open64 = _open;
  if (!_mmap64)
    _mmap64 = (void *(*)(void *, size_t, int, int, int, off_t))_mmap;
  if (!_fopen64)
    _fopen64 = _fopen;
  oss4_debug_init();
}

static inline void init(void) { pthread_once(&init_once, do_init); }

/* ---- open ---------------------------------------------------------------- */
static int emul_open(const char *file, int oflag, oss4_class_t cls) {
  int fd;
  xfd_t *x;

  switch (cls) {
  case OSS4_CLASS_PCM:
    fd = lib_oss_pcm_open(file, oflag);
    break;
  case OSS4_CLASS_MIXER:
    fd = lib_oss_mixer_open(file, oflag);
    break;
  case OSS4_CLASS_MIDI:
    fd = lib_oss_midi_open(file, oflag);
    break;
  default:
    errno = ENOENT;
    return -1;
  }
  if (fd < 0)
    return fd;
  x = calloc(1, sizeof(*x));
  if (!x || tab_put(fd, x) < 0) {
    int save = ENOMEM;
    free(x);
    ops[cls].close(fd);
    errno = save;
    return -1;
  }
  x->cls = cls;
  x->oflags = oflag & ~(O_CREAT | O_EXCL | O_TRUNC);
  return fd;
}

/* Should this path be handled by the emulation?  Returns the parsed path. */
static int want_emul_dp(const char *file, oss4_devpath_t *dp) {
  if (!file || oss4_parse_path(file, dp) < 0)
    return 0;
  /* AOSS4_PREFER_REAL=1: leave real device nodes alone if they exist */
  if (getenv("AOSS4_PREFER_REAL") && _access && _access(file, F_OK) == 0)
    return 0;
  /* a MIDI node for a device that does not exist must look absent */
  if (dp->cls == OSS4_CLASS_MIDI && dp->card < 0 &&
      dp->index >= oss4_count_midi())
    return 0;
  return 1;
}

static int want_emul(const char *file, oss4_class_t *cls) {
  oss4_devpath_t dp;
  if (!want_emul_dp(file, &dp))
    return 0;
  *cls = dp.cls;
  return 1;
}

/* /dev/sndstat: a memfd holding generated text; plain read() works on it. */
static int sndstat_open(int oflag) {
  char *txt = oss4_sndstat_text();
  int fd;
  size_t len, off = 0;

  if (!txt) {
    errno = ENOMEM;
    return -1;
  }
  if ((oflag & O_ACCMODE) != O_RDONLY) {
    free(txt);
    errno = EACCES;
    return -1;
  }
  fd = memfd_create("sndstat", MFD_CLOEXEC);
  if (fd < 0) {
    free(txt);
    return -1;
  }
  len = strlen(txt);
  while (off < len) {
    ssize_t w = _write(fd, txt + off, len - off);
    if (w <= 0)
      break;
    off += (size_t)w;
  }
  free(txt);
  lseek(fd, 0, SEEK_SET);
  return fd;
}

static int do_open(int (*real)(const char *, int, ...), const char *file,
                   int oflag, mode_t mode) {
  oss4_devpath_t dp;
  init();
  if (want_emul_dp(file, &dp)) {
    if (dp.type == OSS_DEVICE_SNDSTAT)
      return sndstat_open(oflag);
    return emul_open(file, oflag, dp.cls);
  }
  return real(file, oflag, mode);
}

#define OPEN_MODE()                                                            \
  mode_t mode = 0;                                                             \
  if (oflag & (O_CREAT | 020000000 /* O_TMPFILE */)) {                         \
    va_list ap;                                                                \
    va_start(ap, oflag);                                                       \
    mode = va_arg(ap, mode_t);                                                 \
    va_end(ap);                                                                \
  }

int open(const char *file, int oflag, ...) {
  OPEN_MODE();
  init();
  return do_open(_open, file, oflag, mode);
}
int open64(const char *file, int oflag, ...) {
  OPEN_MODE();
  init();
  return do_open(_open64, file, oflag, mode);
}
int __open_2(const char *file, int oflag) { return open(file, oflag); }
int __open64_2(const char *file, int oflag) { return open64(file, oflag); }

int openat(int dirfd, const char *file, int oflag, ...) {
  int (*real)(int, const char *, int, ...);
  OPEN_MODE();
  init();
  if (dirfd == AT_FDCWD || file[0] == '/')
    return do_open(_open, file, oflag, mode);
  *(void **)&real = dlsym(RTLD_NEXT, "openat");
  return real(dirfd, file, oflag, mode);
}

int openat64(int dirfd, const char *file, int oflag, ...) {
  int (*real)(int, const char *, int, ...);
  OPEN_MODE();
  init();
  if (dirfd == AT_FDCWD || file[0] == '/')
    return do_open(_open64, file, oflag, mode);
  *(void **)&real = dlsym(RTLD_NEXT, "openat64");
  return real(dirfd, file, oflag, mode);
}
int __openat_2(int dirfd, const char *file, int oflag) {
  return openat(dirfd, file, oflag);
}
int __openat64_2(int dirfd, const char *file, int oflag) {
  return openat64(dirfd, file, oflag);
}

/* ---- close / read / write / ioctl / fcntl -------------------------------- */
int close(int fd) {
  xfd_t *x;
  int r;
  init();
  x = tab_take(fd); /* removed first: the emulation's own close(fd) */
  if (!x)           /* of the dummy descriptor must hit libc        */
    return _close(fd);
  r = ops[x->cls].close(fd);
  free(x);
  return r;
}

ssize_t write(int fd, const void *buf, size_t n) {
  xfd_t *x;
  init();
  x = tab_get(fd);
  return x ? ops[x->cls].write(fd, buf, n) : _write(fd, buf, n);
}

ssize_t read(int fd, void *buf, size_t n) {
  xfd_t *x;
  init();
  x = tab_get(fd);
  return x ? ops[x->cls].read(fd, buf, n) : _read(fd, buf, n);
}

int ioctl(int fd, unsigned long request, ...) {
  va_list ap;
  void *arg;
  xfd_t *x;
  int r;

  init();
  va_start(ap, request);
  arg = va_arg(ap, void *);
  va_end(ap);
  x = tab_get(fd);
  if (!x)
    return _ioctl(fd, request, arg);
  r = ops[x->cls].ioctl(fd, request, arg);
  if (r == 0 && request == SNDCTL_DSP_NONBLOCK)
    x->oflags |= O_NONBLOCK;
  return r;
}

int fcntl(int fd, int cmd, ...) {
  va_list ap;
  long arg;
  xfd_t *x;

  init();
  va_start(ap, cmd);
  arg = va_arg(ap, long);
  va_end(ap);
  x = tab_get(fd);
  if (!x)
    return _fcntl(fd, cmd, arg);
  switch (cmd) {
  case F_GETFL:
    return x->oflags;
  case F_SETFL: {
    int nb = !!(arg & O_NONBLOCK);
    if (ops[x->cls].nonblock(fd, nb) < 0)
      return -1;
    x->oflags = (x->oflags & ~(O_NONBLOCK | O_APPEND | O_ASYNC)) |
                (int)(arg & (O_NONBLOCK | O_APPEND | O_ASYNC));
    return 0;
  }
  case F_DUPFD:
  case F_DUPFD_CLOEXEC:
    errno = ENOTSUP; /* a duplicate could not be tracked */
    return -1;
  default:
    return _fcntl(fd, cmd, arg);
  }
}
int fcntl64(int fd, int cmd, ...) {
  va_list ap;
  long arg;
  va_start(ap, cmd);
  arg = va_arg(ap, long);
  va_end(ap);
  return fcntl(fd, cmd, arg);
}

/* ---- dup family: emulated descriptors cannot be duplicated ----------------
 */
int dup(int fd) {
  init();
  if (tab_get(fd)) {
    errno = ENOTSUP;
    return -1;
  }
  return _dup(fd);
}
int dup2(int fd, int fd2) {
  init();
  if (tab_get(fd)) {
    errno = ENOTSUP;
    return -1;
  }
  if (fd != fd2 && tab_get(fd2))
    close(fd2); /* keep our table consistent */
  return _dup2(fd, fd2);
}
int dup3(int fd, int fd2, int flags) {
  init();
  if (tab_get(fd)) {
    errno = ENOTSUP;
    return -1;
  }
  if (fd != fd2 && tab_get(fd2))
    close(fd2);
  return _dup3(fd, fd2, flags);
}

/* ---- mmap ---------------------------------------------------------------- */
void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
  xfd_t *x;
  void *r;
  init();
  x = (flags & MAP_ANONYMOUS) ? NULL : tab_get(fd);
  if (!x)
    return _mmap(addr, len, prot, flags, fd, off);
  r = ops[x->cls].mmap(addr, len, prot, flags, fd, off);
  if (r != MAP_FAILED && r != NULL) {
    pthread_mutex_lock(&tab_lock);
    x->mmap_area = r;
    pthread_mutex_unlock(&tab_lock);
  }
  return r;
}
void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
  return mmap(addr, len, prot, flags, fd, off);
}

int munmap(void *addr, size_t len) {
  int fd;
  init();
  fd = tab_find_mmap(addr);
  if (fd < 0)
    return _munmap(addr, len);
  {
    xfd_t *x = tab_get(fd);
    return x ? ops[x->cls].munmap(fd, addr, len) : _munmap(addr, len);
  }
}

/* ---- poll / select ---------------------------------------------------------
 */
static int is_pollable(int fd) {
  xfd_t *x = tab_get(fd);
  return x && ops[x->cls].poll_fds;
}

static int poll_emul(struct pollfd *pfds, nfds_t nfds, int timeout) {
  nfds_t k;
  size_t total = 0, idx = 0;
  struct pollfd *p;
  int *start, *cnt, rc, ready = 0;
  oss4_class_t *cls;

  for (k = 0; k < nfds; k++) {
    xfd_t *x = pfds[k].fd >= 0 ? tab_get(pfds[k].fd) : NULL;
    if (x && ops[x->cls].poll_fds) {
      int n = ops[x->cls].poll_fds(pfds[k].fd);
      total += n > 0 ? (size_t)n : 0;
    } else
      total++;
  }
  p = malloc((total + 1) * sizeof(*p));
  start = malloc((nfds + 1) * sizeof(int) * 2);
  cls = malloc((nfds + 1) * sizeof(*cls));
  if (!p || !start || !cls) {
    free(p);
    free(start);
    free(cls);
    errno = ENOMEM;
    return -1;
  }
  cnt = start + nfds;
  for (k = 0; k < nfds; k++) {
    xfd_t *x = pfds[k].fd >= 0 ? tab_get(pfds[k].fd) : NULL;
    start[k] = (int)idx;
    if (x)
      cls[k] = x->cls;
    if (x && ops[x->cls].poll_fds) {
      int c = ops[x->cls].poll_prepare(pfds[k].fd, pfds[k].events, &p[idx]);
      if (c < 0) {
        free(p);
        free(start);
        free(cls);
        return -1;
      }
      cnt[k] = c;
      idx += (size_t)c;
    } else {
      p[idx] = pfds[k];
      p[idx].revents = 0;
      cnt[k] = -1; /* pass-through */
      idx++;
    }
  }
  if (alsa_oss_debug)
    fprintf(stderr, "alsa-oss4: poll %lu fds -> %zu real, timeout %d\n",
            (unsigned long)nfds, idx, timeout);
  rc = _poll(p, (nfds_t)idx, timeout);
  if (rc <= 0) {
    int save = errno;
    if (rc == 0)
      for (k = 0; k < nfds; k++)
        pfds[k].revents = 0;
    free(p);
    free(start);
    free(cls);
    errno = save;
    return rc;
  }
  for (k = 0; k < nfds; k++) {
    short revents = 0;
    if (cnt[k] < 0)
      revents = p[start[k]].revents;
    else if (cnt[k] > 0) {
      int r = ops[cls[k]].poll_result(pfds[k].fd, &p[start[k]]);
      if (r < 0)
        revents = POLLNVAL;
      else {
        if (r & OSS_WAIT_EVENT_ERROR)
          revents |= POLLERR;
        if (r & OSS_WAIT_EVENT_READ)
          revents |= POLLIN;
        if (r & OSS_WAIT_EVENT_WRITE)
          revents |= POLLOUT;
      }
    }
    pfds[k].revents = revents;
    if (revents)
      ready++;
  }
  free(p);
  free(start);
  free(cls);
  return ready;
}

int poll(struct pollfd *pfds, nfds_t nfds, int timeout) {
  nfds_t k;
  init();
  for (k = 0; k < nfds; k++)
    if (pfds[k].fd >= 0 && is_pollable(pfds[k].fd))
      return poll_emul(pfds, nfds, timeout);
  return _poll(pfds, nfds, timeout);
}
int __poll(struct pollfd *pfds, nfds_t nfds, int timeout) {
  return poll(pfds, nfds, timeout);
}

int ppoll(struct pollfd *pfds, nfds_t nfds, const struct timespec *ts,
          const sigset_t *sigmask) {
  nfds_t k;
  int ms, rc, save;
  sigset_t old;

  init();
  for (k = 0; k < nfds; k++)
    if (pfds[k].fd >= 0 && is_pollable(pfds[k].fd))
      break;
  if (k == nfds) {
    int (*real)(struct pollfd *, nfds_t, const struct timespec *,
                const sigset_t *);
    *(void **)&real = dlsym(RTLD_NEXT, "ppoll");
    if (!real) {
      errno = ENOSYS;
      return -1;
    }
    return real(pfds, nfds, ts, sigmask);
  }
  ms = ts ? (int)(ts->tv_sec * 1000 + (ts->tv_nsec + 999999) / 1000000) : -1;
  /* not atomic, unlike the real ppoll, but adequate for the emulation */
  if (sigmask)
    pthread_sigmask(SIG_SETMASK, sigmask, &old);
  rc = poll_emul(pfds, nfds, ms);
  save = errno;
  if (sigmask)
    pthread_sigmask(SIG_SETMASK, &old, NULL);
  errno = save;
  return rc;
}

static int select_emul(int nfds, fd_set *r, fd_set *w, fd_set *e,
                       int timeout_ms) {
  struct pollfd *p;
  int fd, n = 0, rc, total = 0, i;

  p = calloc((size_t)nfds + 1, sizeof(*p));
  if (!p) {
    errno = ENOMEM;
    return -1;
  }
  for (fd = 0; fd < nfds; fd++) {
    short ev = 0;
    if (r && FD_ISSET(fd, r))
      ev |= POLLIN;
    if (w && FD_ISSET(fd, w))
      ev |= POLLOUT;
    if (e && FD_ISSET(fd, e))
      ev |= POLLPRI;
    if (ev) {
      p[n].fd = fd;
      p[n].events = ev;
      n++;
    }
  }
  rc = poll_emul(p, (nfds_t)n, timeout_ms);
  if (rc < 0) {
    free(p);
    return -1;
  }
  if (r)
    FD_ZERO(r);
  if (w)
    FD_ZERO(w);
  if (e)
    FD_ZERO(e);
  for (i = 0; i < n; i++) {
    short rev = p[i].revents;
    if (!rev)
      continue;
    if (r && (p[i].events & POLLIN) && (rev & (POLLIN | POLLHUP | POLLERR))) {
      FD_SET(p[i].fd, r);
      total++;
    }
    if (w && (p[i].events & POLLOUT) && (rev & (POLLOUT | POLLERR))) {
      FD_SET(p[i].fd, w);
      total++;
    }
    if (e && (p[i].events & POLLPRI) && (rev & POLLPRI)) {
      FD_SET(p[i].fd, e);
      total++;
    }
  }
  free(p);
  return total;
}

static int sets_have_emul(int nfds, fd_set *r, fd_set *w, fd_set *e) {
  int fd;
  for (fd = 0; fd < nfds && fd < FD_SETSIZE; fd++) {
    if (!((r && FD_ISSET(fd, r)) || (w && FD_ISSET(fd, w)) ||
          (e && FD_ISSET(fd, e))))
      continue;
    if (is_pollable(fd))
      return 1;
  }
  return 0;
}

int select(int nfds, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv) {
  init();
  if (!sets_have_emul(nfds, r, w, e))
    return _select(nfds, r, w, e, tv);
  /* the remaining-time update Linux does for select() is not emulated */
  return select_emul(nfds, r, w, e,
                     tv ? (int)(tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000)
                        : -1);
}

int pselect(int nfds, fd_set *r, fd_set *w, fd_set *e,
            const struct timespec *ts, const sigset_t *sm) {
  sigset_t old;
  int rc, save;
  init();
  if (!sets_have_emul(nfds, r, w, e)) {
    int (*real)(int, fd_set *, fd_set *, fd_set *, const struct timespec *,
                const sigset_t *);
    *(void **)&real = dlsym(RTLD_NEXT, "pselect");
    if (!real) {
      errno = ENOSYS;
      return -1;
    }
    return real(nfds, r, w, e, ts, sm);
  }
  if (sm)
    pthread_sigmask(SIG_SETMASK, sm, &old);
  rc = select_emul(
      nfds, r, w, e,
      ts ? (int)(ts->tv_sec * 1000 + (ts->tv_nsec + 999999) / 1000000) : -1);
  save = errno;
  if (sm)
    pthread_sigmask(SIG_SETMASK, &old, NULL);
  errno = save;
  return rc;
}

/* ---- access()/stat(): programs probe for device nodes before opening them --
 */
#if defined(__GLIBC__) &&                                                      \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#define AOSS4_WRAP_STAT 1

static int (*_stat)(const char *, struct stat *);
static int (*_lstat)(const char *, struct stat *);
static int (*_stat64)(const char *, struct stat64 *);
static int (*_lstat64)(const char *, struct stat64 *);
static int (*_fstatat)(int, const char *, struct stat *, int);
static int (*_fstatat64)(int, const char *, struct stat64 *, int);
static int (*_statx)(int, const char *, int, unsigned int, struct statx *);
static int (*_faccessat)(int, const char *, int, int);

static void stat_resolve(void) {
  static int done;
  if (done)
    return;
  done = 1;
  RESOLVE(_stat, "stat");
  RESOLVE(_lstat, "lstat");
  RESOLVE(_stat64, "stat64");
  RESOLVE(_lstat64, "lstat64");
  RESOLVE(_fstatat, "fstatat");
  RESOLVE(_fstatat64, "fstatat64");
  RESOLVE(_statx, "statx");
  RESOLVE(_faccessat, "faccessat");
}

/* OSS3 minor numbers: mixer 0, midi 2, dsp 3, audio 4, dspW 5, sndstat 6, adsp
 * 12 */
static dev_t fake_rdev(const oss4_devpath_t *dp) {
  int minor = dp->type == OSS_DEVICE_SNDSTAT ? 6 : dp->type;
  if (dp->cls != OSS4_CLASS_NONE && dp->index > 0 && dp->index < 16)
    minor += dp->index << 4;
  return makedev(OSS_MAJOR, minor);
}

static int fake_fill(struct stat *st, const oss4_devpath_t *dp) {
  if (_stat && _stat("/dev/null", st) < 0)
    return -1;
  st->st_mode = S_IFCHR | 0666;
  st->st_rdev = fake_rdev(dp);
  st->st_nlink = 1;
  return 0;
}
static int fake_fill64(struct stat64 *st, const oss4_devpath_t *dp) {
  if (_stat64 && _stat64("/dev/null", st) < 0)
    return -1;
  st->st_mode = S_IFCHR | 0666;
  st->st_rdev = fake_rdev(dp);
  st->st_nlink = 1;
  return 0;
}

int stat(const char *path, struct stat *st) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  return want_emul_dp(path, &dp) ? fake_fill(st, &dp) : _stat(path, st);
}
int lstat(const char *path, struct stat *st) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  return want_emul_dp(path, &dp) ? fake_fill(st, &dp) : _lstat(path, st);
}
int stat64(const char *path, struct stat64 *st) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  return want_emul_dp(path, &dp) ? fake_fill64(st, &dp) : _stat64(path, st);
}
int lstat64(const char *path, struct stat64 *st) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  return want_emul_dp(path, &dp) ? fake_fill64(st, &dp) : _lstat64(path, st);
}
int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  if (path[0] == '/' && want_emul_dp(path, &dp))
    return fake_fill(st, &dp);
  return _fstatat(dirfd, path, st, flags);
}
int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  if (path[0] == '/' && want_emul_dp(path, &dp))
    return fake_fill64(st, &dp);
  return _fstatat64(dirfd, path, st, flags);
}
int statx(int dirfd, const char *path, int flags, unsigned int mask,
          struct statx *stx) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  if (path[0] == '/' && want_emul_dp(path, &dp)) {
    dev_t rd = fake_rdev(&dp);
    if (_statx(AT_FDCWD, "/dev/null", 0, mask, stx) < 0)
      return -1;
    stx->stx_mode = S_IFCHR | 0666;
    stx->stx_rdev_major = major(rd);
    stx->stx_rdev_minor = minor(rd);
    stx->stx_nlink = 1;
    return 0;
  }
  return _statx(dirfd, path, flags, mask, stx);
}
int faccessat(int dirfd, const char *path, int mode, int flags) {
  oss4_devpath_t dp;
  init();
  stat_resolve();
  if (path[0] == '/' && want_emul_dp(path, &dp))
    return 0;
  return _faccessat(dirfd, path, mode, flags);
}
#endif /* glibc >= 2.33 */

int access(const char *path, int mode) {
  oss4_devpath_t dp;
  init();
  if (want_emul_dp(path, &dp))
    return 0; /* emulated nodes are always accessible */
  return _access(path, mode);
}

/* ---- stdio: programs that fopen("/dev/dsp") ------------------------------ */
struct fd_cookie {
  int fd;
};

static ssize_t fdc_read(void *c, char *b, size_t n) {
  return read(((struct fd_cookie *)c)->fd, b, n);
}
static ssize_t fdc_write(void *c, const char *b, size_t n) {
  return write(((struct fd_cookie *)c)->fd, b, n);
}
static int fdc_seek(void *c ATTRIBUTE_UNUSED, off64_t *pos ATTRIBUTE_UNUSED,
                    int wh ATTRIBUTE_UNUSED) {
  errno = ESPIPE;
  return -1;
}
static int fdc_close(void *c) {
  int r = close(((struct fd_cookie *)c)->fd);
  free(c);
  return r;
}

static FILE *fake_fopen(const char *path, const char *mode, int extra) {
  cookie_io_functions_t fns = {fdc_read, fdc_write, fdc_seek, fdc_close};
  struct fd_cookie *c = malloc(sizeof(*c));
  int rd = 0, wr = 0, fl;
  const char *m;
  FILE *f;

  if (!c)
    return NULL;
  for (m = mode; *m; m++) {
    if (*m == 'r')
      rd = 1;
    if (*m == 'w' || *m == 'a')
      wr = 1;
    if (*m == '+')
      rd = wr = 1;
  }
  fl = (rd && wr) ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
  c->fd = open(path, fl | extra, 0666);
  if (c->fd < 0) {
    free(c);
    return NULL;
  }
  f = fopencookie(c, mode, fns);
  if (!f) {
    int save = errno;
    close(c->fd);
    free(c);
    errno = save;
    return NULL;
  }
#ifdef __GLIBC__
  f->_fileno = c->fd; /* so that fileno(f) is usable for ioctl() */
#endif
  return f;
}

FILE *fopen(const char *path, const char *mode) {
  oss4_class_t cls;
  init();
  if (want_emul(path, &cls))
    return fake_fopen(path, mode, 0);
  return _fopen(path, mode);
}
FILE *fopen64(const char *path, const char *mode) {
  oss4_class_t cls;
  init();
  if (want_emul(path, &cls))
    return fake_fopen(path, mode, 0);
  return _fopen64(path, mode);
}
