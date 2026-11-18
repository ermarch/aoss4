/*
 *  OSS -> ALSA raw MIDI emulation (/dev/midiNN, /dev/amidiN)
 *  GPL v2 or later.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

typedef struct _oss_midi {
  int fileno;
  snd_rawmidi_t *in;
  snd_rawmidi_t *out;
  struct _oss_midi *next;
} oss_midi_t;

static oss_midi_t *midi_fds = NULL;

static oss_midi_t *look_for_fd(int fd) {
  oss_midi_t *r;
  for (r = midi_fds; r; r = r->next)
    if (r->fileno == fd)
      return r;
  return NULL;
}

static void remove_fd(oss_midi_t *x) {
  oss_midi_t **p;
  for (p = &midi_fds; *p; p = &(*p)->next)
    if (*p == x) {
      *p = x->next;
      return;
    }
}

int lib_oss_midi_open(const char *file, int oflag) {
  oss4_devpath_t dp;
  oss4_dev_info_t di;
  oss_midi_t *m;
  char name[64];
  int fd, err, card, dev, mode = 0;
  snd_rawmidi_t **in = NULL, **out = NULL;

  oss4_debug_init();
  if (oss4_parse_path(file, &dp) < 0 || dp.cls != OSS4_CLASS_MIDI) {
    errno = ENOENT;
    return -1;
  }
  if (dp.card >= 0) {
    card = dp.card;
    dev = dp.device < 0 ? 0 : dp.device;
  } else if (oss4_enum_midi(dp.index, &di) == 0) {
    card = di.card;
    dev = di.device;
  } else {
    errno = ENODEV;
    return -1;
  }
  snprintf(name, sizeof(name), "hw:%d,%d", card, dev);

  fd = oss4_open_dummy(oflag);
  if (fd < 0)
    return -1;
  m = calloc(1, sizeof(*m));
  if (!m) {
    close(fd);
    errno = ENOMEM;
    return -1;
  }
  switch (oflag & O_ACCMODE) {
  case O_RDONLY:
    in = &m->in;
    break;
  case O_WRONLY:
    out = &m->out;
    break;
  default:
    in = &m->in;
    out = &m->out;
    break;
  }
  if (oflag & O_NONBLOCK)
    mode |= SND_RAWMIDI_NONBLOCK;
  err = snd_rawmidi_open(in, out, name, mode);
  if (err < 0) {
    free(m);
    close(fd);
    errno = err == -ENOENT ? ENODEV : -err;
    return -1;
  }
  m->fileno = fd;
  m->next = midi_fds;
  midi_fds = m;
  DEBUG("midi open(%s) -> fd %d (ALSA %s)\n", file, fd, name);
  return fd;
}

int lib_oss_midi_close(int fd) {
  oss_midi_t *m = look_for_fd(fd);
  if (!m) {
    errno = EBADF;
    return -1;
  }
  if (m->out) {
    snd_rawmidi_drain(m->out);
    snd_rawmidi_close(m->out);
  }
  if (m->in)
    snd_rawmidi_close(m->in);
  remove_fd(m);
  free(m);
  close(fd);
  return 0;
}

int lib_oss_midi_nonblock(int fd, int nonblock) {
  oss_midi_t *m = look_for_fd(fd);
  if (!m) {
    errno = EBADF;
    return -1;
  }
  if (m->in)
    snd_rawmidi_nonblock(m->in, nonblock);
  if (m->out)
    snd_rawmidi_nonblock(m->out, nonblock);
  return 0;
}

ssize_t lib_oss_midi_read(int fd, void *buf, size_t n) {
  oss_midi_t *m = look_for_fd(fd);
  ssize_t res;

  if (!m || !m->in) {
    errno = EBADF;
    return -1;
  }
  res = snd_rawmidi_read(m->in, buf, n);
  if (res < 0) {
    errno = (int)-res; /* EAGAIN stays EAGAIN; 0 would mean EOF */
    return -1;
  }
  return res;
}

ssize_t lib_oss_midi_write(int fd, const void *buf, size_t n) {
  oss_midi_t *m = look_for_fd(fd);
  ssize_t res;

  if (!m || !m->out) {
    errno = EBADF;
    return -1;
  }
  res = snd_rawmidi_write(m->out, buf, n);
  if (res < 0) {
    errno = (int)-res;
    return -1;
  }
  return res;
}

int lib_oss_midi_ioctl(int fd, unsigned long cmd, void *arg) {
  int handled;

  if (!look_for_fd(fd)) {
    errno = EBADF;
    return -1;
  }
  if (oss4_sys_ioctl(cmd, arg, &handled)) {
    if (handled < 0) {
      errno = -handled;
      return -1;
    }
    return 0;
  }
  if (cmd == OSS_GETVERSION && arg) {
    *(int *)arg = OSS4_EMUL_VERSION;
    return 0;
  }
  errno = ENOTTY;
  return -1;
}

int lib_oss_midi_poll_fds(int fd) {
  oss_midi_t *m = look_for_fd(fd);
  int n = 0;
  if (!m) {
    errno = EBADF;
    return -1;
  }
  if (m->in)
    n += snd_rawmidi_poll_descriptors_count(m->in);
  if (m->out)
    n += snd_rawmidi_poll_descriptors_count(m->out);
  return n;
}

int lib_oss_midi_poll_prepare(int fd, int events, struct pollfd *ufds) {
  oss_midi_t *m = look_for_fd(fd);
  int n = 0;
  if (!m) {
    errno = EBADF;
    return -1;
  }
  if (m->in && (events & POLLIN)) {
    int c = snd_rawmidi_poll_descriptors_count(m->in);
    snd_rawmidi_poll_descriptors(m->in, ufds + n, c);
    n += c;
  }
  if (m->out && (events & POLLOUT)) {
    int c = snd_rawmidi_poll_descriptors_count(m->out);
    snd_rawmidi_poll_descriptors(m->out, ufds + n, c);
    n += c;
  }
  return n;
}

/* ufds layout matches the preceding prepare call; events are re-derived
 * from the descriptors' own event masks. */
int lib_oss_midi_poll_result(int fd, struct pollfd *ufds) {
  oss_midi_t *m = look_for_fd(fd);
  int result = 0, off = 0;
  unsigned short rev;

  if (!m) {
    errno = EBADF;
    return -1;
  }
  if (m->in && (ufds[off].events & POLLIN)) {
    int c = snd_rawmidi_poll_descriptors_count(m->in);
    if (snd_rawmidi_poll_descriptors_revents(m->in, ufds + off, c, &rev) >= 0) {
      if (rev & POLLIN)
        result |= OSS_WAIT_EVENT_READ;
      if (rev & (POLLERR | POLLNVAL))
        result |= OSS_WAIT_EVENT_ERROR;
    }
    off += c;
  }
  if (m->out && (ufds[off].events & POLLOUT)) {
    int c = snd_rawmidi_poll_descriptors_count(m->out);
    if (snd_rawmidi_poll_descriptors_revents(m->out, ufds + off, c, &rev) >=
        0) {
      if (rev & POLLOUT)
        result |= OSS_WAIT_EVENT_WRITE;
      if (rev & (POLLERR | POLLNVAL))
        result |= OSS_WAIT_EVENT_ERROR;
    }
  }
  return result;
}
