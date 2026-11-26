/*
 * devpath.c - OSS device node parsing and ALSA device enumeration
 *
 * OSS4 numbers /dev/dspN and /dev/midiNN globally across all cards, whereas
 * OSS3 (and classic aoss) used N as the card number.  We follow OSS4 and map
 * the global index onto ALSA (card, device) pairs by enumerating the system.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

int alsa_oss_debug = 0;
snd_output_t *alsa_oss_debug_out = NULL;

void oss4_debug_init(void)
{
	if (getenv("ALSA_OSS_DEBUG") || getenv("ALSA_OSS4_DEBUG")) {
		alsa_oss_debug = 1;
		if (!alsa_oss_debug_out &&
		    snd_output_stdio_attach(&alsa_oss_debug_out, stderr, 0) < 0)
			alsa_oss_debug_out = NULL;
	}
}

static void quiet_handler(const char *file ATTRIBUTE_UNUSED, int line ATTRIBUTE_UNUSED,
			  const char *func ATTRIBUTE_UNUSED, int err ATTRIBUTE_UNUSED,
			  const char *fmt ATTRIBUTE_UNUSED, ...)
{
}

static int quiet_depth;

void oss4_quiet_begin(void)
{
	if (quiet_depth++ == 0)
		snd_lib_error_set_handler(quiet_handler);
}

void oss4_quiet_end(void)
{
	if (quiet_depth > 0 && --quiet_depth == 0)
		snd_lib_error_set_handler(NULL);
}

int oss4_open_dummy(int oflag)
{
	int fl = (oflag & O_ACCMODE) | (oflag & O_CLOEXEC);
	return open("/dev/null", fl);
}

/* ---- path parsing ------------------------------------------------------- */

/* Match prefix followed by digits only (possibly none). */
static int match_num(const char *s, const char *prefix, int *num, int *has)
{
	size_t n = strlen(prefix);
	const char *p;
	if (strncmp(s, prefix, n) != 0)
		return 0;
	p = s + n;
	*num = 0;
	*has = 0;
	if (!*p)
		return 1;
	*has = 1;
	for (; *p; p++)
		if (!isdigit((unsigned char)*p))
			return 0;
	*num = atoi(s + n);
	return 1;
}

/* "oss_hdaudio0" -> 0 ; "oss_envy24ht1" -> 1 (trailing digit run). */
static int trailing_number(const char *s, size_t len)
{
	size_t i = len;
	while (i > 0 && isdigit((unsigned char)s[i - 1]))
		i--;
	return i == len ? 0 : atoi(s + i);
}

int oss4_parse_path(const char *path, oss4_devpath_t *out)
{
	const char *n;
	int num, has = 0;

	memset(out, 0, sizeof(*out));
	out->cls = OSS4_CLASS_NONE;
	out->card = out->device = -1;
	if (!path || strncmp(path, "/dev/", 5) != 0)
		return -1;
	n = path + 5;
	if (strncmp(n, "sound/", 6) == 0)
		n += 6;

	if (strcmp(n, "sndstat") == 0) {
		out->type = OSS_DEVICE_SNDSTAT;     /* cls stays NONE: handled by the shim */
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
		if (match_num(leaf, "pcm", &num, &has)) {
			out->cls = OSS4_CLASS_PCM;
			out->type = OSS_DEVICE_DSP;
			out->device = num;
		} else if (match_num(leaf, "mix", &num, &has)) {
			out->cls = OSS4_CLASS_MIXER;
			out->type = OSS_DEVICE_MIXER;
			out->device = num;
		} else if (match_num(leaf, "midi", &num, &has)) {
			out->cls = OSS4_CLASS_MIDI;
			out->type = OSS_DEVICE_MIDI;
			out->device = num;
		} else
			return -1;
		out->index = out->card;
		out->has_index = 1;
		return 0;
	}

	/* order matters: dspW before dsp, amixer/amidi before mixer/midi */
	if      (match_num(n, "dspW", &num, &has)) { out->cls = OSS4_CLASS_PCM;   out->type = OSS_DEVICE_DSPW; }
	else if (match_num(n, "dsp", &num, &has)) { out->cls = OSS4_CLASS_PCM;   out->type = OSS_DEVICE_DSP; }
	else if (match_num(n, "adsp", &num, &has)) { out->cls = OSS4_CLASS_PCM;   out->type = OSS_DEVICE_ADSP; }
	else if (match_num(n, "audio", &num, &has)) { out->cls = OSS4_CLASS_PCM;   out->type = OSS_DEVICE_AUDIO; }
	else if (match_num(n, "amixer", &num, &has)) { out->cls = OSS4_CLASS_MIXER; out->type = OSS_DEVICE_AMIXER; }
	else if (match_num(n, "mixer", &num, &has)) { out->cls = OSS4_CLASS_MIXER; out->type = OSS_DEVICE_MIXER; }
	else if (match_num(n, "admmidi", &num, &has)) { out->cls = OSS4_CLASS_MIDI;  out->type = OSS_DEVICE_ADMMIDI; }
	else if (match_num(n, "amidi", &num, &has)) { out->cls = OSS4_CLASS_MIDI;  out->type = OSS_DEVICE_AMIDI; }
	else if (match_num(n, "midi", &num, &has)) { out->cls = OSS4_CLASS_MIDI;  out->type = OSS_DEVICE_MIDI; }
	else
		return -1;
	out->index = num;
	out->has_index = has;
	return 0;
}

/* ---- readable ioctl names for ALSA_OSS_DEBUG traces ---------------------- */
const char *oss4_ioctl_name(unsigned long cmd)
{
	static const struct { unsigned long cmd; const char *name; } t[] = {
#define N(x) { x, #x }
		N(OSS_GETVERSION), N(SNDCTL_DSP_RESET), N(SNDCTL_DSP_SYNC), N(SNDCTL_DSP_SPEED),
		N(SNDCTL_DSP_STEREO), N(SNDCTL_DSP_GETBLKSIZE), N(SNDCTL_DSP_SETFMT),
		N(SNDCTL_DSP_CHANNELS), N(SNDCTL_DSP_POST), N(SNDCTL_DSP_SUBDIVIDE),
		N(SNDCTL_DSP_SETFRAGMENT), N(SNDCTL_DSP_GETFMTS), N(SNDCTL_DSP_GETOSPACE),
		N(SNDCTL_DSP_GETISPACE), N(SNDCTL_DSP_NONBLOCK), N(SNDCTL_DSP_GETCAPS),
		N(SNDCTL_DSP_GETTRIGGER), N(SNDCTL_DSP_SETTRIGGER), N(SNDCTL_DSP_GETIPTR),
		N(SNDCTL_DSP_GETOPTR), N(SNDCTL_DSP_SETDUPLEX), N(SNDCTL_DSP_GETODELAY),
		N(SOUND_PCM_READ_RATE), N(SOUND_PCM_READ_CHANNELS), N(SOUND_PCM_READ_BITS),
		N(SOUND_MIXER_INFO), N(SOUND_MIXER_READ_DEVMASK), N(SOUND_MIXER_READ_RECMASK),
		N(SOUND_MIXER_READ_STEREODEVS), N(SOUND_MIXER_READ_CAPS),
#undef N
	};
	size_t i;
	for (i = 0; i < sizeof t / sizeof t[0]; i++)
		if (t[i].cmd == cmd)
			return t[i].name;
	if (_IOC_TYPE(cmd) == 'P')
		switch (_IOC_NR(cmd)) {
		case OSS4_P_GETPLAYVOL: return "SNDCTL_DSP_GET/SETPLAYVOL";
		case OSS4_P_GETRECVOL: return "SNDCTL_DSP_GET/SETRECVOL";
		case OSS4_P_GETERROR: return "SNDCTL_DSP_GETERROR";
		case OSS4_P_COOKEDMODE: return "SNDCTL_DSP_COOKEDMODE";
		case OSS4_P_SILENCE: return "SNDCTL_DSP_SILENCE";
		case OSS4_P_SKIP: return "SNDCTL_DSP_SKIP";
		case OSS4_P_HALT_INPUT: return "SNDCTL_DSP_HALT_INPUT";
		case OSS4_P_HALT_OUTPUT: return "SNDCTL_DSP_HALT_OUTPUT/LOW_WATER";
		case OSS4_P_CURRENT_IPTR: return "SNDCTL_DSP_CURRENT_IPTR";
		case OSS4_P_CURRENT_OPTR: return "SNDCTL_DSP_CURRENT_OPTR";
		case OSS4_P_POLICY: return "SNDCTL_DSP_POLICY";
		case OSS4_P_CHNORDER: return "SNDCTL_DSP_GET/SET_CHNORDER";
		case OSS4_P_GETCHANNELMASK: return "SNDCTL_DSP_GETCHANNELMASK";
		case OSS4_P_BIND_CHANNEL: return "SNDCTL_DSP_BIND_CHANNEL";
		}
	if (_IOC_TYPE(cmd) == 'X')
		switch (_IOC_NR(cmd)) {
		case OSS4_X_SYSINFO: return "SNDCTL_SYSINFO";
		case OSS4_X_MIX_NRMIX: return "SNDCTL_MIX_NRMIX";
		case OSS4_X_MIX_NREXT: return "SNDCTL_MIX_NREXT";
		case OSS4_X_AUDIOINFO: return "SNDCTL_AUDIOINFO";
		case OSS4_X_MIXERINFO: return "SNDCTL_MIXERINFO";
		case OSS4_X_CARDINFO: return "SNDCTL_CARDINFO";
		case OSS4_X_ENGINEINFO: return "SNDCTL_ENGINEINFO";
		case OSS4_X_AUDIOINFO_EX: return "SNDCTL_AUDIOINFO_EX";
		default: return "SNDCTL_(X group)";
		}
	return "?";
}

/* ---- enumeration -------------------------------------------------------- */

/*
 * Sound servers (PipeWire, PulseAudio) often leave no "hw:" cards visible
 * to the process although ALSA's "default" PCM works.  In that case we
 * present that default PCM as a single virtual card so that applications
 * that enumerate through SNDCTL_SYSINFO still find something to use.
 */
static int virtual_default(void)
{
	static int cached = -1;
	if (cached < 0) {
		snd_pcm_t *pcm;
		int err;
		oss4_quiet_begin();
		err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
		if (err < 0 && err != -EBUSY)
			err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
		oss4_quiet_end();
		if (err >= 0)
			snd_pcm_close(pcm);
		cached = (err >= 0 || err == -EBUSY);
		DEBUG("alsa-oss4: virtual default device %savailable (err=%d)\n",
		      cached ? "" : "NOT ", err);
	}
	return cached;
}

/*
 * Enumeration results are cached for a couple of seconds.  Applications such
 * as AeonWave issue SNDCTL_AUDIOINFO_EX from their render thread on every
 * period, and uncached each call would open an ALSA control device per card.
 */
#define CACHE_TTL_SEC 2
#define MAX_CARDS 32
#define MAX_DEVS  256

static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static time_t mono_sec(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + 1;                 /* never 0, 0 means "empty cache" */
}

typedef struct { int alsa; char name[80]; char longname[160]; } card_cache_t;
static card_cache_t cards[MAX_CARDS];
static int ncards;
static time_t cards_ts;

/* AOSS4_NO_HW=1: pretend no hardware cards exist (hermetic tests, debugging) */
static int no_hw(void)
{
	const char *e = getenv("AOSS4_NO_HW");
	return e && *e && *e != '0';
}

static void cards_refresh(void)
{
	int card = -1;
	pthread_mutex_lock(&cache_lock);
	if (cards_ts && mono_sec() - cards_ts < CACHE_TTL_SEC) {
		pthread_mutex_unlock(&cache_lock);
		return;
	}
	ncards = 0;
	while (!no_hw() && snd_card_next(&card) >= 0 && card >= 0 && ncards < MAX_CARDS) {
		char *sn = NULL, *ln = NULL;
		card_cache_t *c = &cards[ncards++];
		memset(c, 0, sizeof(*c));
		c->alsa = card;
		if (snd_card_get_name(card, &sn) >= 0 && sn)
			snprintf(c->name, sizeof(c->name), "%s", sn);
		if (snd_card_get_longname(card, &ln) >= 0 && ln)
			snprintf(c->longname, sizeof(c->longname), "%s", ln);
		free(sn);
		free(ln);
	}
	cards_ts = mono_sec();
	pthread_mutex_unlock(&cache_lock);
}

/* OSS4 card number (ordinal, 0..numcards-1) -> ALSA card number; -1 = none */
int oss4_card_nth(int nth)
{
	int r = -1;
	cards_refresh();
	pthread_mutex_lock(&cache_lock);
	if (nth >= 0 && nth < ncards)
		r = cards[nth].alsa;
	pthread_mutex_unlock(&cache_lock);
	return r;
}

int oss4_count_cards(void)
{
	int n;
	cards_refresh();
	pthread_mutex_lock(&cache_lock);
	n = ncards;
	pthread_mutex_unlock(&cache_lock);
	if (n == 0) {
		DEBUG("alsa-oss4: snd_card_next found no cards\n");
		if (virtual_default())
			n = 1;
	}
	return n;
}

/* Cut at a comma or word boundary and drop trailing punctuation. */
static void shorten(char *s, size_t max)
{
	size_t len = strlen(s);
	if (len <= max)
		return;
	s[max] = 0;
	{
		/* prefer to cut at a comma ("..., irq 18" -> "..."), else at a space */
		char *cut = strrchr(s, ',');
		if (!cut || cut < s + max / 2)
			cut = (s[max - 1] != ' ' && s[max - 1] != ',') ? strrchr(s, ' ') : NULL;
		if (cut && cut > s + max / 2)
			*cut = 0;
	}
	len = strlen(s);
	while (len && (s[len - 1] == ' ' || s[len - 1] == ','))
		s[--len] = 0;
}

/*
 * CARDINFO strings.  AeonWave and similar applications build
 *     devname = shortname + " " + longname
 * and recognise an engine by AUDIOINFO.name == devname + " " + interface,
 * but oss_audioinfo.name only holds 63 characters.  The long name is
 * therefore shortened so that "<short> <long> pcmNNN" always fits.
 */
int oss4_card_names(int ordinal, char *shortname, size_t slen, char *longname, size_t llen)
{
	char sbuf[80] = "", lbuf[160] = "";
	int alsa = -1;
	size_t max_long;

	if (ordinal < 0 || ordinal >= oss4_count_cards())
		return -ENXIO;
	pthread_mutex_lock(&cache_lock);
	if (ordinal < ncards) {
		alsa = cards[ordinal].alsa;
		snprintf(sbuf, sizeof sbuf, "%s", cards[ordinal].name);
		snprintf(lbuf, sizeof lbuf, "%s", cards[ordinal].longname);
	}
	pthread_mutex_unlock(&cache_lock);

	if (!sbuf[0])
		snprintf(sbuf, sizeof sbuf, "ALSA");
	/* ALSA long names normally repeat the short name first */
	if (!strncmp(lbuf, sbuf, strlen(sbuf))) {
		const char *rest = lbuf + strlen(sbuf);
		while (*rest == ' ')
			rest++;
		memmove(lbuf, rest, strlen(rest) + 1);
	}
	if (!lbuf[0]) {
		if (alsa >= 0)
			snprintf(lbuf, sizeof lbuf, "(hw:%d)", alsa);
		else
			snprintf(lbuf, sizeof lbuf, "default device");
	}
	snprintf(shortname, slen, "%s", sbuf);          /* field is 16 bytes in OSS4 */
	max_long = 63 - 2 - 6 - strlen(shortname);      /* " " + " pcmNNN" */
	shorten(lbuf, max_long);
	snprintf(longname, llen, "%s", lbuf);
	return 0;
}

static void fill_info(oss4_dev_info_t *info, int ordinal, int card, int dev, int play, int cap,
		      const char *dname, const char *cname)
{
	memset(info, 0, sizeof(*info));
	info->ordinal = ordinal;
	info->card = card;
	info->device = dev;
	info->playback = play;
	info->capture = cap;
	snprintf(info->name, sizeof(info->name), "%s", dname ? dname : "PCM");
	snprintf(info->cardname, sizeof(info->cardname), "%s", cname ? cname : "");
}

/*
 * PCM engines are single-direction, as on real OSS4: a duplex ALSA device
 * shows up as two engines (playback first, then capture).  MIDI ports keep
 * both directions together.  Returns the number of entries stored.
 */
static int collect(int is_midi, oss4_dev_info_t *arr, int max)
{
	int card = -1, count = 0, ordinal = 0;

	while (!no_hw() && snd_card_next(&card) >= 0 && card >= 0) {
		char name[16];
		snd_ctl_t *ctl;
		int dev = -1, cerr;
		char *cn = NULL;

		ordinal++;
		snprintf(name, sizeof(name), "hw:%d", card);
		cerr = snd_ctl_open(&ctl, name, 0);
		if (cerr < 0) {
			DEBUG("alsa-oss4: snd_ctl_open(%s) failed: %s\n", name, snd_strerror(cerr));
			continue;
		}
		if (snd_card_get_name(card, &cn) < 0)
			cn = NULL;
		for (;;) {
			int err = is_midi ? snd_ctl_rawmidi_next_device(ctl, &dev)
					  : snd_ctl_pcm_next_device(ctl, &dev);
			int play = 0, cap = 0;
			const char *dn = NULL, *dn2 = NULL;

			if (err < 0 || dev < 0)
				break;
			if (is_midi) {
				snd_rawmidi_info_t *mi;
				snd_rawmidi_info_alloca(&mi);
				snd_rawmidi_info_set_device(mi, dev);
				snd_rawmidi_info_set_subdevice(mi, 0);
				snd_rawmidi_info_set_stream(mi, SND_RAWMIDI_STREAM_OUTPUT);
				play = snd_ctl_rawmidi_info(ctl, mi) >= 0;
				if (play) dn = snd_rawmidi_info_get_name(mi);
				snd_rawmidi_info_set_stream(mi, SND_RAWMIDI_STREAM_INPUT);
				cap = snd_ctl_rawmidi_info(ctl, mi) >= 0;
				if (cap && !dn) dn = snd_rawmidi_info_get_name(mi);
				if (!play && !cap)
					continue;
				if (count < max)
					fill_info(&arr[count], ordinal - 1, card, dev, play, cap, dn, cn);
				count++;
			} else {
				snd_pcm_info_t *pi;
				snd_pcm_info_alloca(&pi);
				snd_pcm_info_set_device(pi, dev);
				snd_pcm_info_set_subdevice(pi, 0);
				snd_pcm_info_set_stream(pi, SND_PCM_STREAM_PLAYBACK);
				play = snd_ctl_pcm_info(ctl, pi) >= 0;
				if (play) dn = snd_pcm_info_get_name(pi);
				snd_pcm_info_set_stream(pi, SND_PCM_STREAM_CAPTURE);
				cap = snd_ctl_pcm_info(ctl, pi) >= 0;
				if (cap) dn2 = snd_pcm_info_get_name(pi);
				if (play) {
					if (count < max)
						fill_info(&arr[count], ordinal - 1, card, dev, 1, 0, dn, cn);
					count++;
				}
				if (cap) {
					if (count < max)
						fill_info(&arr[count], ordinal - 1, card, dev, 0, 1, dn2, cn);
					count++;
				}
			}
		}
		free(cn);
		snd_ctl_close(ctl);
	}
	if (!is_midi && count == 0 && virtual_default() && max >= 2) {
		fill_info(&arr[0], 0, -1, 0, 1, 0, "default", "ALSA");
		fill_info(&arr[1], 0, -1, 0, 0, 1, "default", "ALSA");
		count = 2;
	}
	return count < max ? count : max;
}

static oss4_dev_info_t dev_cache[2][MAX_DEVS];
static int dev_count[2];
static time_t dev_ts[2];

static int cached_list(int is_midi)
{
	int n;
	pthread_mutex_lock(&cache_lock);
	if (!dev_ts[is_midi] || mono_sec() - dev_ts[is_midi] >= CACHE_TTL_SEC) {
		dev_count[is_midi] = collect(is_midi, dev_cache[is_midi], MAX_DEVS);
		dev_ts[is_midi] = mono_sec();
	}
	n = dev_count[is_midi];
	pthread_mutex_unlock(&cache_lock);
	return n;
}

static int enum_devices(int is_midi, int nth, oss4_dev_info_t *info)
{
	int n = cached_list(is_midi), rc = -ENOENT;
	if (nth < 0)
		return n;
	pthread_mutex_lock(&cache_lock);
	if (nth < dev_count[is_midi]) {
		*info = dev_cache[is_midi][nth];
		rc = 0;
	}
	pthread_mutex_unlock(&cache_lock);
	return rc;
}

int oss4_count_pcm(void)  { int r = enum_devices(0, -1, NULL); return r < 0 ? 0 : r; }
int oss4_count_midi(void) { int r = enum_devices(1, -1, NULL); return r < 0 ? 0 : r; }
int oss4_enum_pcm(int nth, oss4_dev_info_t *info)  { return nth < 0 ? -ENOENT : enum_devices(0, nth, info); }
int oss4_enum_midi(int nth, oss4_dev_info_t *info) { return nth < 0 ? -ENOENT : enum_devices(1, nth, info); }
