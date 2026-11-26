/*
 *  OSS v4 -> ALSA emulation: internal interfaces
 *  Based on alsa-oss (Abramo Bagnara, Jaroslav Kysela), GPL v2 or later.
 */
#ifndef ALSA_OSS4_EMUL_H
#define ALSA_OSS4_EMUL_H

#include <alsa/asoundlib.h>
#include <poll.h>
#include <stdio.h>
#include <sys/select.h>
#include <sys/types.h>

#include "oss4-compat.h"

#ifndef ATTRIBUTE_UNUSED
#define ATTRIBUTE_UNUSED __attribute__((__unused__))
#endif

#define OSS_DEVICE_MIXER     0
#define OSS_DEVICE_SEQUENCER 1
#define OSS_DEVICE_MIDI      2
#define OSS_DEVICE_DSP       3
#define OSS_DEVICE_AUDIO     4
#define OSS_DEVICE_DSPW      5
#define OSS_DEVICE_SNDSTAT   6
#define OSS_DEVICE_MUSIC     8
#define OSS_DEVICE_DMMIDI    9
#define OSS_DEVICE_DMFM      10
#define OSS_DEVICE_AMIXER    11
#define OSS_DEVICE_ADSP      12
#define OSS_DEVICE_AMIDI     13
#define OSS_DEVICE_ADMMIDI   14

#define OSS_WAIT_EVENT_READ  (1 << 0)
#define OSS_WAIT_EVENT_WRITE (1 << 1)
#define OSS_WAIT_EVENT_ERROR (1 << 2)

extern int alsa_oss_debug;
extern snd_output_t *alsa_oss_debug_out;
void oss4_debug_init(void);

#define DEBUG(...) \
	do { if (alsa_oss_debug) fprintf(stderr, __VA_ARGS__); } while (0)

/* ---- device path parsing / enumeration (devpath.c) --------------------- */
typedef enum {
	OSS4_CLASS_NONE = -1,
	OSS4_CLASS_PCM = 0,
	OSS4_CLASS_MIXER,
	OSS4_CLASS_MIDI,
	OSS4_CLASS_COUNT
} oss4_class_t;

typedef struct {
	oss4_class_t cls;
	int type;     /* OSS_DEVICE_* */
	int index;    /* number in the node name (global OSS4 numbering) */
	int has_index; /* 1 if the node name carried an explicit number (dsp2 vs dsp) */
	int card;     /* explicit ALSA card from /dev/oss/<drv>N/..., else -1 */
	int device;   /* explicit ALSA device from .../pcmM, else -1 */
} oss4_devpath_t;

int oss4_parse_path(const char *path, oss4_devpath_t *out);
const char *oss4_ioctl_name(unsigned long cmd);   /* for debug traces */

typedef struct {
	int ordinal;                 /* OSS4 card number (0..numcards-1) */
	int card, device;            /* ALSA card (-1 = virtual default) and device */
	int playback, capture;       /* PCM engines have exactly one of these set */
	char name[80];
	char cardname[80];
} oss4_dev_info_t;

/* Silence alsa-lib's own error printing while probing candidate PCM names. */
void oss4_quiet_begin(void);
void oss4_quiet_end(void);

int oss4_count_cards(void);
int oss4_card_nth(int ordinal);      /* OSS4 card number -> ALSA card, -1 if none */
int oss4_card_names(int ordinal, char *shortname, size_t slen, char *longname, size_t llen);
int oss4_count_pcm(void);
int oss4_enum_pcm(int nth, oss4_dev_info_t *info);   /* 0 or -ENOENT */
int oss4_count_midi(void);
int oss4_enum_midi(int nth, oss4_dev_info_t *info);

/* ---- SNDCTL_SYSINFO & friends (oss4-sys.c) ----------------------------- */
/* Returns 1 if handled (*ret = 0 / -errno), 0 if the command is not ours. */
int oss4_sys_ioctl(unsigned long cmd, void *arg, int *ret);
/* Size-bounded copy of a result structure to the application. */
void oss4_copy_out(unsigned long cmd, void *arg, const void *src, size_t len);

char *oss4_sndstat_text(void);   /* malloc()ed text for /dev/sndstat */

/* ---- per-class entry points ------------------------------------------- */
int lib_oss_pcm_open(const char *path, int oflag);
int lib_oss_pcm_close(int fd);
int lib_oss_pcm_nonblock(int fd, int nonblock);
ssize_t lib_oss_pcm_read(int fd, void *buf, size_t count);
ssize_t lib_oss_pcm_write(int fd, const void *buf, size_t count);
void *lib_oss_pcm_mmap(void *start, size_t length, int prot, int flags, int fd, off_t offset);
int lib_oss_pcm_munmap(int fd, void *start, size_t length);
int lib_oss_pcm_ioctl(int fd, unsigned long request, void *arg);
int lib_oss_pcm_poll_fds(int fd);
int lib_oss_pcm_poll_prepare(int fd, int events, struct pollfd *ufds);
int lib_oss_pcm_poll_result(int fd, struct pollfd *ufds);

int lib_oss_mixer_open(const char *path, int oflag);
int lib_oss_mixer_close(int fd);
int lib_oss_mixer_ioctl(int fd, unsigned long request, void *arg);

int lib_oss_midi_open(const char *path, int oflag);
int lib_oss_midi_close(int fd);
int lib_oss_midi_nonblock(int fd, int nonblock);
ssize_t lib_oss_midi_read(int fd, void *buf, size_t n);
ssize_t lib_oss_midi_write(int fd, const void *buf, size_t n);
int lib_oss_midi_ioctl(int fd, unsigned long request, void *arg);
int lib_oss_midi_poll_fds(int fd);
int lib_oss_midi_poll_prepare(int fd, int events, struct pollfd *ufds);
int lib_oss_midi_poll_result(int fd, struct pollfd *ufds);

/* Dummy descriptor handed to the application.  It is a real fd (/dev/null)
 * so it occupies a slot in the process fd table and survives fork/exec. */
int oss4_open_dummy(int oflag);

#endif /* ALSA_OSS4_EMUL_H */
