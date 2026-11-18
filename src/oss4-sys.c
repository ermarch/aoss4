/*
 * oss4-sys.c - OSS4 system-information ioctls (SNDCTL_SYSINFO, AUDIOINFO,
 * MIXERINFO, CARDINFO ...).  They are valid on any OSS descriptor, so the
 * pcm, mixer and midi front ends all try this first.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "alsa-oss4-emul.h"

void oss4_copy_out(unsigned long cmd, void *arg, const void *src, size_t len) {
  size_t room = _IOC_SIZE(cmd);
  memcpy(arg, src, len < room ? len : room);
  if (room > len)
    memset((char *)arg + len, 0, room - len);
}

static int fill_audioinfo(unsigned long cmd, void *arg) {
  oss4_audioinfo_t ai;
  oss4_dev_info_t di;
  int dev = *(int *)arg, rc;
  int fmts = AFMT_U8 | AFMT_S16_LE | AFMT_S16_BE | AFMT_S24_LE | AFMT_S32_LE |
             AFMT_FLOAT | AFMT_MU_LAW | AFMT_A_LAW | AFMT_S8 | AFMT_U16_LE |
             AFMT_U16_BE | AFMT_S24_PACKED;
  static const unsigned int rates[] = {8000,  11025,  16000, 22050,
                                       32000, 44100,  48000, 88200,
                                       96000, 176400, 192000};
  unsigned i;

  if (dev < 0)
    dev = 0;
  rc = oss4_enum_pcm(dev, &di);
  if (rc < 0)
    return rc;
  memset(&ai, 0, sizeof(ai));
  ai.dev = dev;
  snprintf(ai.name, sizeof(ai.name), "%.28s %.34s", di.cardname, di.name);
  ai.caps = (di.playback ? PCM_CAP_OUTPUT : 0) |
            (di.capture ? PCM_CAP_INPUT : 0) |
            (di.playback && di.capture ? DSP_CAP_DUPLEX : 0) |
            DSP_CAP_REALTIME | DSP_CAP_TRIGGER | DSP_CAP_MMAP;
  ai.iformats = di.capture ? fmts : 0;
  ai.oformats = di.playback ? fmts : 0;
  ai.card_number = di.card;
  ai.port_number = di.device;
  ai.mixer_dev = di.card;
  ai.legacy_device = dev;
  ai.enabled = 1;
  ai.min_rate = 8000;
  ai.max_rate = 192000;
  ai.min_channels = 1;
  ai.max_channels = 8;
  ai.binding = DSP_BIND_FRONT;
  if (di.card < 0)
    snprintf(ai.handle, sizeof(ai.handle), "alsa:default");
  else
    snprintf(ai.handle, sizeof(ai.handle), "alsa:%d,%d", di.card, di.device);
  ai.nrates = sizeof(rates) / sizeof(rates[0]);
  for (i = 0; i < ai.nrates && i < OSS4_MAX_SAMPLE_RATES; i++)
    ai.rates[i] = rates[i];
  ai.latency = -1;
  snprintf(ai.devnode, sizeof(ai.devnode), "dsp%d", dev);
  ai.next_play_engine = ai.next_rec_engine = -1;
  oss4_copy_out(cmd, arg, &ai, sizeof(ai));
  return 0;
}

int oss4_sys_ioctl(unsigned long cmd, void *arg, int *ret) {
  int err = 0;

  if (_IOC_TYPE(cmd) != 'X')
    return 0;
  if (!arg) {
    *ret = -EFAULT;
    return 1;
  }
  switch (_IOC_NR(cmd)) {
  case OSS4_X_SYSINFO: {
    oss4_sysinfo_t si;
    memset(&si, 0, sizeof(si));
    memset(si.filler, 0xff, sizeof(si.filler));
    snprintf(si.product, sizeof(si.product), "OSS4-on-ALSA");
    snprintf(si.version, sizeof(si.version), "4.2");
    si.versionnum = OSS4_EMUL_VERSION;
    snprintf(si.license, sizeof(si.license), "GPL");
    si.numaudios = si.numaudioengines = oss4_count_pcm();
    si.nummidis = oss4_count_midi();
    si.nummixers = si.numcards = oss4_count_cards();
    oss4_copy_out(cmd, arg, &si, sizeof(si));
    break;
  }
  case OSS4_X_MIX_NRMIX:
    *(int *)arg = oss4_count_cards();
    break;
  case OSS4_X_MIX_NREXT:
    *(int *)arg = 0; /* extended controls are not exported */
    break;
  case OSS4_X_MIX_EXTINFO:
  case OSS4_X_MIX_READ:
  case OSS4_X_MIX_WRITE:
  case OSS4_X_MIX_ENUMINFO:
    err = -EINVAL;
    break;
  case OSS4_X_AUDIOINFO:
  case OSS4_X_ENGINEINFO:
  case OSS4_X_AUDIOINFO_EX:
    err = fill_audioinfo(cmd, arg);
    break;
  case OSS4_X_MIXERINFO: {
    oss4_mixerinfo_t mi;
    int dev = *(int *)arg;
    char *cn = NULL;
    if (dev < 0)
      dev = 0;
    if (dev >= oss4_count_cards()) {
      err = -ENXIO;
      break;
    }
    memset(&mi, 0, sizeof(mi));
    mi.dev = dev;
    snprintf(mi.id, sizeof(mi.id), "alsa%d", dev);
    if (snd_card_get_name(dev, &cn) >= 0 && cn) {
      snprintf(mi.name, sizeof(mi.name), "%s", cn);
      free(cn);
    } else
      snprintf(mi.name, sizeof(mi.name), "ALSA default");
    mi.card_number = dev;
    mi.enabled = 1;
    mi.priority = 0;
    snprintf(mi.devnode, sizeof(mi.devnode), "mixer%d", dev);
    mi.legacy_device = dev;
    oss4_copy_out(cmd, arg, &mi, sizeof(mi));
    break;
  }
  case OSS4_X_CARDINFO: {
    oss4_card_info_t ci;
    int card = *(int *)arg;
    char *sn = NULL, *ln = NULL;
    if (card < 0 || card >= oss4_count_cards()) {
      err = -ENXIO;
      break;
    }
    memset(&ci, 0, sizeof(ci));
    ci.card = card;
    if (snd_card_get_name(card, &sn) >= 0 && sn) {
      snprintf(ci.shortname, sizeof(ci.shortname), "%s", sn);
      free(sn);
    }
    if (snd_card_get_longname(card, &ln) >= 0 && ln) {
      snprintf(ci.longname, sizeof(ci.longname), "%s", ln);
      free(ln);
    }
    if (!ci.shortname[0])
      snprintf(ci.shortname, sizeof(ci.shortname), "ALSA");
    if (!ci.longname[0])
      snprintf(ci.longname, sizeof(ci.longname), "ALSA default device");
    oss4_copy_out(cmd, arg, &ci, sizeof(ci));
    break;
  }
  case OSS4_X_MIDIINFO:
  default:
    err = -EINVAL;
    break;
  }
  *ret = err;
  return 1;
}

/* Text for /dev/sndstat, in the spirit of the real OSS4 one. Caller frees. */
char *oss4_sndstat_text(void) {
  size_t cap = 4096, len = 0;
  char *buf = malloc(cap);
  int n, i;
  oss4_dev_info_t di;

  if (!buf)
    return NULL;
#define ADD(...)                                                               \
  do {                                                                         \
    int w_ = snprintf(buf + len, cap - len, __VA_ARGS__);                      \
    if (w_ > 0 && (size_t)w_ < cap - len)                                      \
      len += (size_t)w_;                                                       \
  } while (0)
  ADD("Open Sound System 4.2 (emulated on ALSA by aoss4)\n");
  ADD("Platform: Linux\n\nInstalled drivers:\nType 1: ALSA (aoss4 "
      "emulation)\n\n");
  ADD("Audio devices:\n");
  n = oss4_count_pcm();
  for (i = 0; i < n && cap - len > 256; i++)
    if (oss4_enum_pcm(i, &di) == 0)
      ADD("%d: %s %s%s\n", i, di.cardname, di.name,
          di.playback && di.capture ? " (DUPLEX)"
          : di.capture              ? " (INPUT)"
                                    : " (OUTPUT)");
  ADD("\nMidi devices:\n");
  n = oss4_count_midi();
  for (i = 0; i < n && cap - len > 256; i++)
    if (oss4_enum_midi(i, &di) == 0)
      ADD("%d: %s %s\n", i, di.cardname, di.name);
  ADD("\nMixers:\n");
  n = oss4_count_cards();
  for (i = 0; i < n; i++)
    ADD("%d: ALSA mixer %d\n", i, i);
#undef ADD
  return buf;
}
