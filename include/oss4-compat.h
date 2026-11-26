/*
 * oss4-compat.h - OSS v4 definitions missing from <linux/soundcard.h>
 *
 * Linux ships the OSS v3 header.  OSS v4 programs expect additional ioctls,
 * sample formats and structures.  Everything here is guarded so that the real
 * OSS4 <sys/soundcard.h> (if the program was built with it) wins.
 *
 * NOTE: values were written from the published OSS4 header.  Structures are
 * only ever *written* up to _IOC_SIZE(cmd) bytes (see oss4-sys.c), so a size
 * mismatch with the application's own header can never overflow its buffer.
 */
#ifndef OSS4_COMPAT_H
#define OSS4_COMPAT_H

#include <linux/soundcard.h>
#include <sys/ioctl.h>

#ifndef _SIO
#define _SIO(x, y)        _IO(x, y)
#endif
#ifndef _SIOR
#define _SIOR(x, y, t)    _IOR(x, y, t)
#endif
#ifndef _SIOW
#define _SIOW(x, y, t)    _IOW(x, y, t)
#endif
#ifndef _SIOWR
#define _SIOWR(x, y, t)   _IOWR(x, y, t)
#endif

/* Version we report (OSS 4.2).  Applications test (v >> 16) >= 4. */
#define OSS4_EMUL_VERSION 0x040004

#ifndef OSS_MAJOR
#define OSS_MAJOR 14
#endif
#ifndef OSS_GETVERSION
#define OSS_GETVERSION _SIOR('M', 118, int)
#endif

/* ---- sample formats ---------------------------------------------------- */
#ifndef AFMT_VORBIS
#define AFMT_VORBIS      0x00000800
#endif
#ifndef AFMT_S32_LE
#define AFMT_S32_LE      0x00001000
#endif
#ifndef AFMT_S32_BE
#define AFMT_S32_BE      0x00002000
#endif
#ifndef AFMT_FLOAT
#define AFMT_FLOAT       0x00004000
#endif
#ifndef AFMT_S24_LE
#define AFMT_S24_LE      0x00008000
#endif
#ifndef AFMT_S24_BE
#define AFMT_S24_BE      0x00010000
#endif
#ifndef AFMT_SPDIF_RAW
#define AFMT_SPDIF_RAW   0x00020000
#endif
#ifndef AFMT_S24_PACKED
#define AFMT_S24_PACKED  0x00040000
#endif
#ifndef AFMT_AC3
#define AFMT_AC3         0x00000400
#endif

/* ---- capabilities ------------------------------------------------------ */
#ifndef PCM_CAP_INPUT
#define PCM_CAP_INPUT    0x00010000
#endif
#ifndef PCM_CAP_OUTPUT
#define PCM_CAP_OUTPUT   0x00020000
#endif
#ifndef PCM_CAP_VIRTUAL
#define PCM_CAP_VIRTUAL  0x00040000
#endif
#ifndef DSP_BIND_FRONT
#define DSP_BIND_QUERY      0x00000000
#define DSP_BIND_FRONT      0x00000001
#define DSP_BIND_SURR       0x00000002
#define DSP_BIND_CENTER_LFE 0x00000004
#endif

/* ---- structures -------------------------------------------------------- */
#define OSS4_MAX_SAMPLE_RATES 20

typedef struct oss4_sysinfo {
	char product[32];
	char version[32];
	int  versionnum;
	char options[128];
	int  numaudios;
	int  openedaudio[8];
	int  numsynths;
	int  nummidis;
	int  numtimers;
	int  nummixers;
	int  openedmidi[8];
	int  numcards;
	int  numaudioengines;
	char license[16];
	char revision_info[256];
	int  filler[172];
} oss4_sysinfo_t;

typedef struct oss4_audioinfo {
	int  dev;
	char name[64];
	int  busy;
	int  pid;
	int  caps;
	int  iformats;
	int  oformats;
	int  magic;
	char cmd[64];
	int  card_number;
	int  port_number;
	int  mixer_dev;
	int  legacy_device;
	int  enabled;
	int  flags;
	int  min_rate;
	int  max_rate;
	int  min_channels;
	int  max_channels;
	int  binding;
	int  rate_source;
	char handle[32];
	unsigned int nrates;
	unsigned int rates[OSS4_MAX_SAMPLE_RATES];
	char song_name[64];
	char label[16];
	int  latency;
	char devnode[32];
	int  next_play_engine;
	int  next_rec_engine;
	int  filler[184];
} oss4_audioinfo_t;

typedef struct oss4_mixerinfo {
	int  dev;
	char id[16];
	char name[32];
	int  modify_counter;
	int  card_number;
	int  port_number;
	char handle[32];
	int  magic;
	int  enabled;
	int  caps;
	int  flags;
	int  nrext;
	int  priority;
	char devnode[32];
	int  legacy_device;
	int  filler[245];
} oss4_mixerinfo_t;

typedef struct oss4_card_info {
	int  card;
	char shortname[16];
	char longname[128];
	int  flags;
	char hw_info[400];
	int  intr_count;
	int  ack_count;
	int  filler[154];
} oss4_card_info_t;

typedef struct oss4_count {
	long long samples;
	int       fifo_samples;
	int       filler[32];
} oss4_count_t;

typedef struct oss4_errinfo {
	int  play_underruns;
	int  rec_overruns;
	unsigned int play_ptradjust;
	unsigned int rec_ptradjust;
	int  play_errorcount;
	int  rec_errorcount;
	int  play_lasterror;
	int  rec_lasterror;
	long play_errorparm;
	long rec_errorparm;
	int  filler[16];
} oss4_errinfo_t;

/* ---- ioctl numbers ('X' group, dispatched on type+nr, never on size) ---- */
#define OSS4_X_SYSINFO      1
#define OSS4_X_MIX_NRMIX    2
#define OSS4_X_MIX_NREXT    3
#define OSS4_X_MIX_EXTINFO  4
#define OSS4_X_MIX_READ     5
#define OSS4_X_MIX_WRITE    6
#define OSS4_X_AUDIOINFO    7
#define OSS4_X_MIX_ENUMINFO 8
#define OSS4_X_MIDIINFO     9
#define OSS4_X_MIXERINFO    10
#define OSS4_X_CARDINFO     11
#define OSS4_X_ENGINEINFO   12
#define OSS4_X_AUDIOINFO_EX 13

/* ---- ioctl numbers ('P' group additions, dispatched on nr) ------------- */
#define OSS4_P_GETPLAYVOL   24
#define OSS4_P_GETERROR     25
#define OSS4_P_SYNCGROUP    28
#define OSS4_P_SYNCSTART    29
#define OSS4_P_COOKEDMODE   30
#define OSS4_P_SILENCE      31
#define OSS4_P_SKIP         32
#define OSS4_P_HALT_INPUT   33
#define OSS4_P_HALT_OUTPUT  34   /* _SIO; LOW_WATER is _SIOW with same nr  */
#define OSS4_P_CURRENT_IPTR 35
#define OSS4_P_CURRENT_OPTR 36
#define OSS4_P_GETRECVOL    41
#define OSS4_P_CHNORDER     42
#define OSS4_P_POLICY       45
#define OSS4_P_GETCHANNELMASK 64
#define OSS4_P_BIND_CHANNEL 65

#define OSS4_CHNORDER_NORMAL 0x0000000087654321ULL

#endif /* OSS4_COMPAT_H */
