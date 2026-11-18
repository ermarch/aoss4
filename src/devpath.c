/*
 * devpath.c - OSS device node parsing and ALSA device enumeration
 *
 * OSS4 numbers /dev/dspN and /dev/midiNN globally across all cards, whereas
 * OSS3 (and classic aoss) used N as the card number.  We follow OSS4 and map
 * the global index onto ALSA (card, device) pairs by enumerating the system.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

int alsa_oss_debug = 0;
snd_output_t *alsa_oss_debug_out = NULL;

void oss4_debug_init(void) {
  if (getenv("ALSA_OSS_DEBUG") || getenv("ALSA_OSS4_DEBUG")) {
    alsa_oss_debug = 1;
    if (!alsa_oss_debug_out &&
        snd_output_stdio_attach(&alsa_oss_debug_out, stderr, 0) < 0)
      alsa_oss_debug_out = NULL;
  }
}

static void quiet_handler(const char *file ATTRIBUTE_UNUSED,
                          int line ATTRIBUTE_UNUSED,
                          const char *func ATTRIBUTE_UNUSED,
                          int err ATTRIBUTE_UNUSED,
                          const char *fmt ATTRIBUTE_UNUSED, ...) {}

static int quiet_depth;

void oss4_quiet_begin(void) {
  if (!alsa_oss_debug && quiet_depth++ == 0)
    snd_lib_error_set_handler(quiet_handler);
}

void oss4_quiet_end(void) {
  if (!alsa_oss_debug && quiet_depth > 0 && --quiet_depth == 0)
    snd_lib_error_set_handler(NULL);
}

int oss4_open_dummy(int oflag) {
  int fl = (oflag & O_ACCMODE) | (oflag & O_CLOEXEC);
  return open("/dev/null", fl);
}

/* ---- path parsing ------------------------------------------------------- */

/* Match prefix followed by digits only (possibly none). */
static int match_num(const char *s, const char *prefix, int *num) {
  size_t n = strlen(prefix);
  const char *p;
  if (strncmp(s, prefix, n) != 0)
    return 0;
  p = s + n;
  *num = 0;
  if (!*p)
    return 1;
  for (; *p; p++)
    if (!isdigit((unsigned char)*p))
      return 0;
  *num = atoi(s + n);
  return 1;
}

/* "oss_hdaudio0" -> 0 ; "oss_envy24ht1" -> 1 (trailing digit run). */
static int trailing_number(const char *s, size_t len) {
  size_t i = len;
  while (i > 0 && isdigit((unsigned char)s[i - 1]))
    i--;
  return i == len ? 0 : atoi(s + i);
}

int oss4_parse_path(const char *path, oss4_devpath_t *out) {
  const char *n;
  int num;

  memset(out, 0, sizeof(*out));
  out->cls = OSS4_CLASS_NONE;
  out->card = out->device = -1;
  if (!path || strncmp(path, "/dev/", 5) != 0)
    return -1;
  n = path + 5;
  if (strncmp(n, "sound/", 6) == 0)
    n += 6;

  if (strcmp(n, "sndstat") == 0) {
    out->type = OSS_DEVICE_SNDSTAT; /* cls stays NONE: handled by the shim */
    return 0;
  }

  /* OSS4 per-device nodes: oss/<driver><card>/{pcm,mix,midi}<M> */
  if (strncmp(n, "oss/", 4) == 0) {
    const char *drv = n + 4, *slash = strchr(drv, '/');
    const char *leaf;
    if (!slash)
      return -1;
    out->card = trailing_number(drv, (size_t)(slash - drv));
    leaf = slash + 1;
    if (match_num(leaf, "pcm", &num)) {
      out->cls = OSS4_CLASS_PCM;
      out->type = OSS_DEVICE_DSP;
      out->device = num;
    } else if (match_num(leaf, "mix", &num)) {
      out->cls = OSS4_CLASS_MIXER;
      out->type = OSS_DEVICE_MIXER;
      out->device = num;
    } else if (match_num(leaf, "midi", &num)) {
      out->cls = OSS4_CLASS_MIDI;
      out->type = OSS_DEVICE_MIDI;
      out->device = num;
    } else
      return -1;
    out->index = out->card;
    return 0;
  }

  /* order matters: dspW before dsp, amixer/amidi before mixer/midi */
  if (match_num(n, "dspW", &num)) {
    out->cls = OSS4_CLASS_PCM;
    out->type = OSS_DEVICE_DSPW;
  } else if (match_num(n, "dsp", &num)) {
    out->cls = OSS4_CLASS_PCM;
    out->type = OSS_DEVICE_DSP;
  } else if (match_num(n, "adsp", &num)) {
    out->cls = OSS4_CLASS_PCM;
    out->type = OSS_DEVICE_ADSP;
  } else if (match_num(n, "audio", &num)) {
    out->cls = OSS4_CLASS_PCM;
    out->type = OSS_DEVICE_AUDIO;
  } else if (match_num(n, "amixer", &num)) {
    out->cls = OSS4_CLASS_MIXER;
    out->type = OSS_DEVICE_AMIXER;
  } else if (match_num(n, "mixer", &num)) {
    out->cls = OSS4_CLASS_MIXER;
    out->type = OSS_DEVICE_MIXER;
  } else if (match_num(n, "admmidi", &num)) {
    out->cls = OSS4_CLASS_MIDI;
    out->type = OSS_DEVICE_ADMMIDI;
  } else if (match_num(n, "amidi", &num)) {
    out->cls = OSS4_CLASS_MIDI;
    out->type = OSS_DEVICE_AMIDI;
  } else if (match_num(n, "midi", &num)) {
    out->cls = OSS4_CLASS_MIDI;
    out->type = OSS_DEVICE_MIDI;
  } else
    return -1;
  out->index = num;
  return 0;
}

/* ---- enumeration -------------------------------------------------------- */

/*
 * Sound servers (PipeWire, PulseAudio) often leave no "hw:" cards visible
 * to the process although ALSA's "default" PCM works.  In that case we
 * present that default PCM as a single OSS4 device so that applications that
 * enumerate through SNDCTL_SYSINFO still find something to use.
 */
static int virtual_default(void) {
  static int cached = -1;
  if (cached < 0) {
    snd_pcm_t *pcm;
    int err;
    oss4_quiet_begin();
    err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK,
                       SND_PCM_NONBLOCK);
    if (err < 0 && err != -EBUSY)
      err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_CAPTURE,
                         SND_PCM_NONBLOCK);
    oss4_quiet_end();
    if (err >= 0)
      snd_pcm_close(pcm);
    cached = (err >= 0 || err == -EBUSY);
    DEBUG("alsa-oss4: virtual default device %savailable (err=%d)\n",
          cached ? "" : "NOT ", err);
  }
  return cached;
}

int oss4_count_cards(void) {
  int card = -1, n = 0, err;
  while ((err = snd_card_next(&card)) >= 0 && card >= 0)
    n++;
  if (n == 0) {
    DEBUG("alsa-oss4: snd_card_next found no cards (err=%d)\n", err);
    if (virtual_default())
      n = 1;
  }
  return n;
}

typedef int (*next_dev_fn)(snd_ctl_t *, int *);

static int enum_devices(int is_midi, int nth, oss4_dev_info_t *info) {
  int card = -1, count = 0;

  while (snd_card_next(&card) >= 0 && card >= 0) {
    char name[16];
    snd_ctl_t *ctl;
    int dev = -1;
    char *cn = NULL;

    snprintf(name, sizeof(name), "hw:%d", card);
    {
      int cerr = snd_ctl_open(&ctl, name, 0);
      if (cerr < 0) {
        DEBUG("alsa-oss4: snd_ctl_open(%s) failed: %s\n", name,
              snd_strerror(cerr));
        continue;
      }
    }
    if (snd_card_get_name(card, &cn) < 0)
      cn = NULL;
    for (;;) {
      int err = is_midi ? snd_ctl_rawmidi_next_device(ctl, &dev)
                        : snd_ctl_pcm_next_device(ctl, &dev);
      if (err < 0 || dev < 0)
        break;
      int play = 0, cap = 0;
      const char *dname = NULL;
      if (is_midi) {
        snd_rawmidi_info_t *mi;
        snd_rawmidi_info_alloca(&mi);
        snd_rawmidi_info_set_device(mi, dev);
        snd_rawmidi_info_set_subdevice(mi, 0);
        snd_rawmidi_info_set_stream(mi, SND_RAWMIDI_STREAM_OUTPUT);
        play = snd_ctl_rawmidi_info(ctl, mi) >= 0;
        if (play)
          dname = snd_rawmidi_info_get_name(mi);
        snd_rawmidi_info_set_stream(mi, SND_RAWMIDI_STREAM_INPUT);
        cap = snd_ctl_rawmidi_info(ctl, mi) >= 0;
        if (cap && !dname)
          dname = snd_rawmidi_info_get_name(mi);
        if (!play && !cap)
          continue;
        if (count++ == nth) {
          memset(info, 0, sizeof(*info));
          info->card = card;
          info->device = dev;
          info->playback = play;
          info->capture = cap;
          snprintf(info->name, sizeof(info->name), "%s",
                   dname ? dname : "MIDI");
          snprintf(info->cardname, sizeof(info->cardname), "%s", cn ? cn : "");
          free(cn);
          snd_ctl_close(ctl);
          return 0;
        }
      } else {
        snd_pcm_info_t *pi;
        snd_pcm_info_alloca(&pi);
        snd_pcm_info_set_device(pi, dev);
        snd_pcm_info_set_subdevice(pi, 0);
        snd_pcm_info_set_stream(pi, SND_PCM_STREAM_PLAYBACK);
        play = snd_ctl_pcm_info(ctl, pi) >= 0;
        if (play)
          dname = snd_pcm_info_get_name(pi);
        snd_pcm_info_set_stream(pi, SND_PCM_STREAM_CAPTURE);
        cap = snd_ctl_pcm_info(ctl, pi) >= 0;
        if (cap && !dname)
          dname = snd_pcm_info_get_name(pi);
        if (!play && !cap)
          continue;
        if (count++ == nth) {
          memset(info, 0, sizeof(*info));
          info->card = card;
          info->device = dev;
          info->playback = play;
          info->capture = cap;
          snprintf(info->name, sizeof(info->name), "%s", dname ? dname : "PCM");
          snprintf(info->cardname, sizeof(info->cardname), "%s", cn ? cn : "");
          free(cn);
          snd_ctl_close(ctl);
          return 0;
        }
      }
    }
    free(cn);
    snd_ctl_close(ctl);
  }
  if (!is_midi && count == 0 && virtual_default()) {
    if (nth < 0)
      return 1;
    if (nth == 0) {
      memset(info, 0, sizeof(*info));
      info->card = -1;
      info->device = 0;
      info->playback = info->capture = 1;
      snprintf(info->name, sizeof(info->name), "default");
      snprintf(info->cardname, sizeof(info->cardname), "ALSA");
      return 0;
    }
  }
  if (nth < 0) /* counting mode */
    return count;
  return -ENOENT;
}

int oss4_count_pcm(void) {
  int r = enum_devices(0, -1, NULL);
  return r < 0 ? 0 : r;
}
int oss4_count_midi(void) {
  int r = enum_devices(1, -1, NULL);
  return r < 0 ? 0 : r;
}
int oss4_enum_pcm(int nth, oss4_dev_info_t *info) {
  return nth < 0 ? -ENOENT : enum_devices(0, nth, info);
}
int oss4_enum_midi(int nth, oss4_dev_info_t *info) {
  return nth < 0 ? -ENOENT : enum_devices(1, nth, info);
}
