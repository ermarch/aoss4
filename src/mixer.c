/*
 *  OSS (v3 + v4) -> ALSA mixer emulation
 *  Derived from alsa-oss, Copyright (c) by Abramo Bagnara
 * <abramo@alsa-project.org>
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 */
#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

typedef struct _oss_mixer {
  int fileno;
  snd_mixer_t *mix;
  unsigned int modify_counter;
  snd_mixer_elem_t *elems[SOUND_MIXER_NRDEVICES];
  struct _oss_mixer *next;
} oss_mixer_t;

static oss_mixer_t *mixer_fds = NULL;

static oss_mixer_t *look_for_fd(int fd) {
  oss_mixer_t *r;
  for (r = mixer_fds; r; r = r->next)
    if (r->fileno == fd)
      return r;
  return NULL;
}

static void insert_fd(oss_mixer_t *x) {
  x->next = mixer_fds;
  mixer_fds = x;
}

static void remove_fd(oss_mixer_t *x) {
  oss_mixer_t **p;
  for (p = &mixer_fds; *p; p = &(*p)->next)
    if (*p == x) {
      *p = x->next;
      return;
    }
}

static int oss_mixer_dev(const char *name, unsigned int index) {
  static const struct {
    const char *name;
    unsigned int index;
  } id[SOUND_MIXER_NRDEVICES] = {
      [SOUND_MIXER_VOLUME] = {"Master", 0},
      [SOUND_MIXER_BASS] = {"Tone Control - Bass", 0},
      [SOUND_MIXER_TREBLE] = {"Tone Control - Treble", 0},
      [SOUND_MIXER_SYNTH] = {"Synth", 0},
      [SOUND_MIXER_PCM] = {"PCM", 0},
      [SOUND_MIXER_SPEAKER] = {"PC Speaker", 0},
      [SOUND_MIXER_LINE] = {"Line", 0},
      [SOUND_MIXER_MIC] = {"Mic", 0},
      [SOUND_MIXER_CD] = {"CD", 0},
      [SOUND_MIXER_IMIX] = {"Monitor Mix", 0},
      [SOUND_MIXER_ALTPCM] = {"PCM", 1},
      [SOUND_MIXER_RECLEV] = {"-- nothing --", 0},
      [SOUND_MIXER_IGAIN] = {"Capture", 0},
      [SOUND_MIXER_OGAIN] = {"Playback", 0},
      [SOUND_MIXER_LINE1] = {"Aux", 0},
      [SOUND_MIXER_LINE2] = {"Aux", 1},
      [SOUND_MIXER_LINE3] = {"Aux", 2},
      [SOUND_MIXER_DIGITAL1] = {"Digital", 0},
      [SOUND_MIXER_DIGITAL2] = {"Digital", 1},
      [SOUND_MIXER_DIGITAL3] = {"Digital", 2},
      [SOUND_MIXER_PHONEIN] = {"Phone", 0},
      [SOUND_MIXER_PHONEOUT] = {"Phone", 1},
      [SOUND_MIXER_VIDEO] = {"Video", 0},
      [SOUND_MIXER_RADIO] = {"Radio", 0},
      [SOUND_MIXER_MONITOR] = {"Monitor", 0},
  };
  unsigned int k;
  for (k = 0; k < SOUND_MIXER_NRDEVICES; ++k)
    if (id[k].name && index == id[k].index && strcmp(name, id[k].name) == 0)
      return (int)k;
  return -1;
}

int lib_oss_mixer_close(int fd) {
  int err = 0;
  oss_mixer_t *mixer = look_for_fd(fd);

  if (!mixer) {
    errno = EBADF;
    return -1;
  }
  if (mixer->mix)
    snd_mixer_close(mixer->mix);
  remove_fd(mixer);
  free(mixer);
  close(fd);
  DEBUG("mixer close(%d) -> %d\n", fd, err);
  return err;
}

static int oss_mixer_elem_callback(snd_mixer_elem_t *elem, unsigned int mask) {
  oss_mixer_t *mixer = snd_mixer_elem_get_callback_private(elem);
  if (mask == SND_CTL_EVENT_MASK_REMOVE) {
    int idx = oss_mixer_dev(snd_mixer_selem_get_name(elem),
                            snd_mixer_selem_get_index(elem));
    if (idx >= 0)
      mixer->elems[idx] = NULL;
    return 0;
  }
  if (mask & SND_CTL_EVENT_MASK_VALUE)
    mixer->modify_counter++;
  return 0;
}

static int oss_mixer_callback(snd_mixer_t *mixer, unsigned int mask,
                              snd_mixer_elem_t *elem) {
  if (mask & SND_CTL_EVENT_MASK_ADD) {
    oss_mixer_t *mix = snd_mixer_get_callback_private(mixer);
    int idx = oss_mixer_dev(snd_mixer_selem_get_name(elem),
                            snd_mixer_selem_get_index(elem));
    if (idx >= 0) {
      mix->elems[idx] = elem;
      snd_mixer_selem_set_playback_volume_range(elem, 0, 100);
      snd_mixer_selem_set_capture_volume_range(elem, 0, 100);
      snd_mixer_elem_set_callback(elem, oss_mixer_elem_callback);
      snd_mixer_elem_set_callback_private(elem, mix);
    }
  }
  return 0;
}

int lib_oss_mixer_open(const char *file, int oflag) {
  oss4_devpath_t dp;
  oss_mixer_t *mixer;
  char name[64];
  int card, fd, result;

  oss4_debug_init();
  if (oss4_parse_path(file, &dp) < 0 || dp.cls != OSS4_CLASS_MIXER) {
    errno = ENOENT;
    return -1;
  }
  card = dp.card >= 0 ? dp.card : dp.index; /* one mixer per card */
  if (dp.type == OSS_DEVICE_AMIXER)
    snprintf(name, sizeof(name), "amixer%d", card);
  else
    snprintf(name, sizeof(name), "mixer%d", card);

  fd = oss4_open_dummy(oflag);
  if (fd < 0)
    return -1;
  mixer = calloc(1, sizeof(*mixer));
  if (!mixer) {
    close(fd);
    errno = ENOMEM;
    return -1;
  }
  result = snd_mixer_open(&mixer->mix, 0);
  if (result < 0)
    goto _error_free;
  oss4_quiet_begin();
  result = snd_mixer_attach(mixer->mix, name);
  if (result < 0) {
    if (card == 0)
      strcpy(name, "default");
    else
      snprintf(name, sizeof(name), "hw:%d", card);
    result = snd_mixer_attach(mixer->mix, name);
  }
  oss4_quiet_end();
  if (result >= 0)
    result = snd_mixer_selem_register(mixer->mix, NULL, NULL);
  if (result >= 0) {
    snd_mixer_set_callback(mixer->mix, oss_mixer_callback);
    snd_mixer_set_callback_private(mixer->mix, mixer);
    result = snd_mixer_load(mixer->mix);
  }
  if (result < 0) {
    /*
     * No usable ALSA mixer (typical with PipeWire/Pulse only setups).
     * OSS4 programs open /dev/mixer first to call SNDCTL_SYSINFO, so
     * keep the descriptor alive as an "information only" mixer with no
     * volume controls instead of failing the open.
     */
    DEBUG("mixer: no ALSA mixer (%s), providing sysinfo-only mixer\n",
          snd_strerror(result));
    snd_mixer_close(mixer->mix);
    mixer->mix = NULL;
  }
  mixer->fileno = fd;
  insert_fd(mixer);
  DEBUG("mixer open(%s) -> %d (ALSA %s)\n", file, fd, name);
  return fd;

_error_free:
  free(mixer);
  close(fd);
  errno = -result;
  return -1;
}

/* ------------------------------------------------------------------------ */

static int oss_mixer_read_recsrc(oss_mixer_t *mixer, unsigned int *ret) {
  unsigned int mask = 0, k;
  int err = 0;
  for (k = 0; k < SOUND_MIXER_NRDEVICES; k++) {
    snd_mixer_elem_t *elem = mixer->elems[k];
    if (elem && snd_mixer_selem_has_capture_switch(elem)) {
      int sw;
      err = snd_mixer_selem_get_capture_switch(elem, SND_MIXER_SCHN_FRONT_LEFT,
                                               &sw);
      if (err < 0)
        break;
      if (sw)
        mask |= 1U << k;
    }
  }
  *ret = mask;
  return err;
}

static int has_any_volume(snd_mixer_elem_t *e) {
  return snd_mixer_selem_has_playback_volume(e) ||
         snd_mixer_selem_has_capture_volume(e);
}

/* Read one channel honouring an optional mute switch. */
static int get_chn(snd_mixer_elem_t *elem, int play,
                   snd_mixer_selem_channel_id_t ch, long *v) {
  int sw = 1, err;
  if (play) {
    if (snd_mixer_selem_has_playback_switch(elem)) {
      err = snd_mixer_selem_get_playback_switch(elem, ch, &sw);
      if (err < 0)
        return err;
    }
    if (!sw) {
      *v = 0;
      return 0;
    }
    return snd_mixer_selem_get_playback_volume(elem, ch, v);
  }
  if (snd_mixer_selem_has_capture_switch(elem)) {
    err = snd_mixer_selem_get_capture_switch(elem, ch, &sw);
    if (err < 0)
      return err;
  }
  /* a capture switch only selects the input source; do not report it as 0 */
  return snd_mixer_selem_get_capture_volume(elem, ch, v);
}

static int mixer_read_volume(snd_mixer_elem_t *elem, int *out) {
  long l, r;
  int play = snd_mixer_selem_has_playback_volume(elem), err;

  if (!play && !snd_mixer_selem_has_capture_volume(elem))
    return -EINVAL;
  err = get_chn(elem, play, SND_MIXER_SCHN_FRONT_LEFT, &l);
  if (err < 0)
    return err;
  if (play ? snd_mixer_selem_is_playback_mono(elem)
           : snd_mixer_selem_is_capture_mono(elem))
    r = l;
  else {
    err = get_chn(elem, play, SND_MIXER_SCHN_FRONT_RIGHT, &r);
    if (err < 0)
      return err;
  }
  *out = (int)(l | (r << 8));
  return 0;
}

static int mixer_write_volume(snd_mixer_elem_t *elem, int val) {
  long lvol = val & 0xff, rvol = (val >> 8) & 0xff;
  int err;

  if (lvol > 100)
    lvol = 100;
  if (rvol > 100)
    rvol = 100;
  if (!has_any_volume(elem))
    return -EINVAL;

  if (snd_mixer_selem_has_playback_volume(elem)) {
    err = snd_mixer_selem_set_playback_volume(elem, SND_MIXER_SCHN_FRONT_LEFT,
                                              lvol);
    if (err < 0)
      return err;
    if (snd_mixer_selem_is_playback_mono(elem)) {
      if (snd_mixer_selem_has_playback_switch(elem)) {
        err = snd_mixer_selem_set_playback_switch(
            elem, SND_MIXER_SCHN_FRONT_LEFT, lvol != 0);
        if (err < 0)
          return err;
      }
    } else {
      err = snd_mixer_selem_set_playback_volume(
          elem, SND_MIXER_SCHN_FRONT_RIGHT, rvol);
      if (err < 0)
        return err;
      if (snd_mixer_selem_has_playback_switch(elem)) {
        if (snd_mixer_selem_has_playback_switch_joined(elem))
          err = snd_mixer_selem_set_playback_switch(
              elem, SND_MIXER_SCHN_FRONT_LEFT, lvol != 0 || rvol != 0);
        else {
          err = snd_mixer_selem_set_playback_switch(
              elem, SND_MIXER_SCHN_FRONT_LEFT, lvol != 0);
          if (err < 0)
            return err;
          err = snd_mixer_selem_set_playback_switch(
              elem, SND_MIXER_SCHN_FRONT_RIGHT, rvol != 0);
        }
        if (err < 0)
          return err;
      }
    }
  }
  if (snd_mixer_selem_has_capture_volume(elem)) {
    err = snd_mixer_selem_set_capture_volume(elem, SND_MIXER_SCHN_FRONT_LEFT,
                                             lvol);
    if (err < 0)
      return err;
    if (!snd_mixer_selem_is_capture_mono(elem)) {
      err = snd_mixer_selem_set_capture_volume(elem, SND_MIXER_SCHN_FRONT_RIGHT,
                                               rvol);
      if (err < 0)
        return err;
    }
  }
  return 0;
}

int lib_oss_mixer_ioctl(int fd, unsigned long cmd, void *arg) {
  int err = 0, handled;
  oss_mixer_t *mixer = look_for_fd(fd);
  snd_mixer_t *mix;
  unsigned int k;

  if (!mixer) {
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
  if (!arg) {
    errno = EFAULT;
    return -1;
  }
  mix = mixer->mix;
  DEBUG("mixer ioctl(%d, 0x%lx)\n", fd, cmd);

  switch (cmd) {
  case OSS_GETVERSION:
    *(int *)arg = OSS4_EMUL_VERSION;
    break;
  case SOUND_MIXER_INFO: {
    mixer_info *info = arg;
    if (mix)
      snd_mixer_handle_events(mix);
    memset(info, 0, sizeof(*info));
    snprintf(info->id, sizeof(info->id), "alsa-oss4");
    snprintf(info->name, sizeof(info->name), "alsa-oss4");
    info->modify_counter = mixer->modify_counter;
    break;
  }
  case SOUND_OLD_MIXER_INFO: {
    _old_mixer_info *info = arg;
    memset(info, 0, sizeof(*info));
    snprintf(info->id, sizeof(info->id), "alsa-oss4");
    snprintf(info->name, sizeof(info->name), "alsa-oss4");
    break;
  }
  case SOUND_MIXER_WRITE_RECSRC: {
    unsigned int mask = *(unsigned int *)arg, old;
    int excl = 0;
    err = oss_mixer_read_recsrc(mixer, &old);
    if (err < 0)
      break;
    for (k = 0; k < SOUND_MIXER_NRDEVICES; k++) {
      snd_mixer_elem_t *elem = mixer->elems[k];
      if (elem && snd_mixer_selem_has_capture_switch(elem)) {
        if (!excl && snd_mixer_selem_has_capture_switch_exclusive(elem) &&
            (mask & ~old)) {
          mask &= ~old;
          excl = 1;
        }
        err =
            snd_mixer_selem_set_capture_switch_all(elem, !!(mask & (1U << k)));
        if (err < 0)
          break;
      }
    }
    if (err < 0)
      break;
  }
  /* fall through */
  case SOUND_MIXER_READ_RECSRC: {
    unsigned int mask;
    err = oss_mixer_read_recsrc(mixer, &mask);
    *(int *)arg = (int)mask;
    break;
  }
  case SOUND_MIXER_READ_DEVMASK: {
    int mask = 0;
    for (k = 0; k < SOUND_MIXER_NRDEVICES; k++)
      if (mixer->elems[k] && has_any_volume(mixer->elems[k]))
        mask |= 1 << k;
    *(int *)arg = mask;
    break;
  }
  case SOUND_MIXER_READ_RECMASK: {
    int mask = 0;
    for (k = 0; k < SOUND_MIXER_NRDEVICES; k++)
      if (mixer->elems[k] &&
          snd_mixer_selem_has_capture_switch(mixer->elems[k]))
        mask |= 1 << k;
    *(int *)arg = mask;
    break;
  }
  case SOUND_MIXER_READ_STEREODEVS: {
    int mask = 0;
    for (k = 0; k < SOUND_MIXER_NRDEVICES; k++) {
      snd_mixer_elem_t *e = mixer->elems[k];
      if (!e)
        continue;
      if ((snd_mixer_selem_has_playback_volume(e) &&
           !snd_mixer_selem_is_playback_mono(e)) ||
          (!snd_mixer_selem_has_playback_volume(e) &&
           snd_mixer_selem_has_capture_volume(e) &&
           !snd_mixer_selem_is_capture_mono(e)))
        mask |= 1 << k;
    }
    *(int *)arg = mask;
    break;
  }
  case SOUND_MIXER_READ_CAPS: {
    *(int *)arg = 0;
    for (k = 0; k < SOUND_MIXER_NRDEVICES; k++)
      if (mixer->elems[k] &&
          snd_mixer_selem_has_capture_switch_exclusive(mixer->elems[k])) {
        *(int *)arg = SOUND_CAP_EXCL_INPUT;
        break;
      }
    break;
  }
  default:
    if (cmd >= MIXER_WRITE(0) && cmd < MIXER_WRITE(SOUND_MIXER_NRDEVICES)) {
      unsigned int dev = cmd & 0xff;
      if (!mixer->elems[dev]) {
        err = -EINVAL;
        break;
      }
      err = mixer_write_volume(mixer->elems[dev], *(int *)arg);
      if (err < 0)
        break;
      err = mixer_read_volume(mixer->elems[dev], (int *)arg);
      break;
    }
    if (cmd >= MIXER_READ(0) && cmd < MIXER_READ(SOUND_MIXER_NRDEVICES)) {
      unsigned int dev = cmd & 0xff;
      if (!mixer->elems[dev]) {
        err = -EINVAL;
        break;
      }
      err = mixer_read_volume(mixer->elems[dev], (int *)arg);
      break;
    }
    err = -ENOTTY;
    break;
  }
  if (err >= 0)
    return 0;
  errno = -err;
  return -1;
}
