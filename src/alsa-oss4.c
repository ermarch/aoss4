/*
 *  OSS v4 -> ALSA compatibility layer (Shim)
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/soundcard.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

/* Function pointer types for underlying calls */
int (*_select)(int n, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
               struct timeval *timeout);
int (*_poll)(struct pollfd *ufds, unsigned int nfds, int timeout);
int (*_open)(const char *file, int oflag, ...);
int (*_close)(int fd);
ssize_t (*_write)(int fd, const void *buf, size_t n);
ssize_t (*_read)(int fd, void *buf, size_t n);
int (*_ioctl)(int fd, unsigned long request, ...);
int (*_fcntl)(int fd, int cmd, ...);
void *(*_mmap)(void *addr, size_t len, int prot, int flags, int fd,
               off_t offset);
int (*_munmap)(void *addr, size_t len);

typedef enum {
  FD_OSS_PCM,
  FD_OSS_MIXER,
  FD_OSS_MIDI,
  FD_CLASSES,
} fd_class_t;

typedef struct {
  int (*close)(int fd);
  ssize_t (*write)(int fd, const void *buf, size_t n);
  ssize_t (*read)(int fd, void *buf, size_t n);
  int (*ioctl)(int fd, unsigned long request, ...);
  int (*fcntl)(int fd, int cmd, ...);
  void *(*mmap)(void *addr, size_t len, int prot, int flags, int fd,
                off_t offset);
  int (*munmap)(void *addr, size_t len);
} ops_t;

typedef struct {
  fd_class_t class;
  void *mmap_area;
} fd_t;

static int open_max;
static fd_t **fds;

/* Operations table for OSS v4 classes */
static ops_t ops[FD_CLASSES] = {
    [FD_OSS_PCM] = {lib_oss_pcm_close, lib_oss_pcm_write, lib_oss_pcm_read,
                    lib_oss_pcm_ioctl, NULL, lib_oss_pcm_mmap,
                    lib_oss_pcm_munmap},
    [FD_OSS_MIXER] = {lib_oss_mixer_close, NULL, NULL, lib_oss_mixer_ioctl,
                      NULL, NULL, NULL},
    [FD_OSS_MIDI] = {lib_oss_midi_close, lib_oss_midi_write, lib_oss_midi_read,
                     lib_oss_midi_ioctl, NULL, NULL, NULL}};

/* Helper to map OSS v4 paths to internal classes */
static fd_class_t get_oss_class(const char *file) {
  if (strncmp(file, "/dev/dsp", 8) == 0 || strncmp(file, "/dev/adsp", 9) == 0 ||
      strncmp(file, "/dev/audio", 10) == 0 ||
      strncmp(file, "/dev/dspW", 9) == 0)
    return FD_OSS_PCM;
  if (strncmp(file, "/dev/mixer", 10) == 0 ||
      strncmp(file, "/dev/amixer", 11) == 0)
    return FD_OSS_MIXER;
  if (strncmp(file, "/dev/midi", 9) == 0 ||
      strncmp(file, "/dev/amidi", 10) == 0 ||
      strncmp(file, "/dev/admmidi", 12) == 0 ||
      strncmp(file, "/dev/sequencer", 13) == 0)
    return FD_OSS_MIDI;
  return -1;
}

int open(const char *file, int oflag, ...) {
  va_list args;
  mode_t mode = 0;
  int fd;
  if (oflag & O_CREAT) {
    va_start(args, oflag);
    mode = va_arg(args, mode_t);
    va_end(args);
  }

  fd = _open(file, oflag, mode);
  if (fd < 0)
    return fd;

  fd_class_t cls = get_oss_class(file);
  if (cls != -1 && fd < open_max) {
    fds[fd] = malloc(sizeof(fd_t));
    fds[fd]->class = cls;
    fds[fd]->mmap_area = NULL;
  }
  return fd;
}

int close(int fd) {
  if (fd < 0 || fd >= open_max || !fds[fd])
    return _close(fd);
  fd_t *xfd = fds[fd];
  int res = ops[xfd->class].close(fd);
  free(xfd);
  fds[fd] = NULL;
  return res;
}

ssize_t write(int fd, const void *buf, size_t n) {
  if (fd < 0 || fd >= open_max || !fds[fd])
    return _write(fd, buf, n);
  return ops[fds[fd]->class].write(fd, buf, n);
}

ssize_t read(int fd, void *buf, size_t n) {
  if (fd < 0 || fd >= open_max || !fds[fd])
    return _read(fd, buf, n);
  return ops[fds[fd]->class].read(fd, buf, n);
}

int ioctl(int fd, unsigned long request, ...) {
  va_list args;
  void *arg;
  va_start(args, request);
  arg = va_arg(args, void *);
  va_end(args);
  if (fd < 0 || fd >= open_max || !fds[fd])
    return _ioctl(fd, request, arg);
  return ops[fds[fd]->class].ioctl(fd, request, arg);
}

/* ... poll, select, mmap etc follow the same pattern ... */

static void initialize() __attribute__((constructor));
static void initialize() {
  if (!getenv("ALSA_OSS_WRAPPER"))
    return;
  open_max = sysconf(_SC_OPEN_MAX);
  fds = calloc(open_max, sizeof(*fds));
  _open = dlsym(RTLD_NEXT, "open");
  _close = dlsym(RTLD_NEXT, "close");
  _write = dlsym(RTLD_NEXT, "write");
  _read = dlsym(RTLD_NEXT, "read");
  _ioctl = dlsym(RTLD_NEXT, "ioctl");
  _mmap = dlsym(RTLD_NEXT, "mmap");
  _munmap = dlsym(RTLD_NEXT, "munmap");
  _poll = dlsym(RTLD_NEXT, "poll");
  _select = dlsym(RTLD_NEXT, "select");
  _fcntl = dlsym(RTLD_NEXT, "fcntl");
}
