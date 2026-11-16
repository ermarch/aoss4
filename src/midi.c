/*
 *  OSS -> ALSA MIDI Compatibility Layer
 *  Uses ALSA Raw MIDI API to emulate OSS MIDI byte streams.
 */

#define _GNU_SOURCE

#include <alsa/asoundlib.h>
#include <alsa/rawmidi.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/soundcard.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

typedef struct _oss_midi {
  int fileno;
  snd_rawmidi_t *midi;
  struct _oss_midi *next;
} oss_midi_t;

static oss_midi_t *midi_fds = NULL;

static oss_midi_t *look_for_fd(int fd) {
  oss_midi_t *result = midi_fds;
  while (result) {
    if (result->fileno == fd)
      return result;
    result = result->next;
  }
  return NULL;
}

static void insert_fd(oss_midi_t *xfd) {
  xfd->next = midi_fds;
  midi_fds = xfd;
}

static void remove_fd(oss_midi_t *xfd) {
  oss_midi_t *result = midi_fds, *prev = NULL;
  while (result) {
    if (result == xfd) {
      if (prev == NULL)
        midi_fds = xfd->next;
      else
        prev->next = xfd->next;
      return;
    }
    prev = result;
    result = result->next;
  }
}

int lib_oss_midi_open(const char *file, int oflag, ...) {
  int result;
  int card, device;
  char name[64];
  oss_midi_t *m;
  int fd;
  mode_t mode = 0;
  va_list args;

  va_start(args, oflag);
  if (oflag & O_CREAT)
    mode = va_arg(args, mode_t);
  va_end(args);

  // Determine ALSA device name from OSS path
  if (strncmp(file, "/dev/midi", 9) == 0) {
    card = atoi(file + 9);
    device = 0;
    sprintf(name, "hw:%d,0", card);
  } else if (strncmp(file, "/dev/amidi", 10) == 0) {
    card = atoi(file + 10);
    device = 0;
    sprintf(name, "hw:%d,0", card);
  } else if (strncmp(file, "/dev/admmidi", 12) == 0) {
    card = atoi(file + 12);
    device = 0;
    sprintf(name, "hw:%d,0", card);
  } else {
    errno = ENOENT;
    return -1;
  }

  // Create a dummy file descriptor
  fd = open("/dev/null", oflag & O_ACCMODE);
  if (fd < 0)
    return -1;

  m = calloc(1, sizeof(oss_midi_t));
  if (!m) {
    close(fd);
    errno = ENOMEM;
    return -1;
  }

  // Corrected: snd_rawmidi_open(in_rmidi, out_rmidi, name, mode)
  // We pass NULL for in_rmidi as we are only opening an output/device stream
  if (snd_rawmidi_open(NULL, &m->midi, name, 0) < 0) {
    free(m);
    close(fd);
    errno = ENODEV;
    return -1;
  }

  m->fileno = fd;
  insert_fd(m);

  DEBUG("midi_open(%s) -> fd %d (ALSA: %s)\n", file, fd, name);
  return fd;
}

int lib_oss_midi_close(int fd) {
  oss_midi_t *m = look_for_fd(fd);
  if (!m) {
    errno = EBADFD;
    return -1;
  }

  snd_rawmidi_close(m->midi);
  remove_fd(m);
  free(m);
  close(fd);
  return 0;
}

ssize_t lib_oss_midi_read(int fd, void *buf, size_t n) {
  oss_midi_t *m = look_for_fd(fd);
  if (!m) {
    errno = EBADFD;
    return -1;
  }

  // snd_rawmidi_read returns bytes read
  int res = snd_rawmidi_read(m->midi, buf, n);
  if (res < 0) {
    if (errno == EAGAIN)
      return 0;
    errno = -res;
    return -1;
  }
  return (ssize_t)res;
}

ssize_t lib_oss_midi_write(int fd, const void *buf, size_t n) {
  oss_midi_t *m = look_for_fd(fd);
  if (!m) {
    errno = EBADFD;
    return -1;
  }

  int res = snd_rawmidi_write(m->midi, buf, n);
  if (res < 0) {
    errno = -res;
    return -1;
  }
  return (ssize_t)res;
}

int lib_oss_midi_ioctl(int fd, unsigned long cmd, ...) {
  oss_midi_t *m = look_for_fd(fd);
  if (!m) {
    errno = EBADFD;
    return -1;
  }

  va_list args;
  void *arg;
  va_start(args, cmd);
  arg = va_arg(args, void *);
  va_end(args);

  if (cmd == OSS_GETVERSION) {
    *(int *)arg = SOUND_VERSION;
    return 0;
  }

  errno = ENOTTY;
  return -1;
}
