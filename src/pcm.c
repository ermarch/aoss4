/*
 *  OSS (v3 + v4) -> ALSA PCM emulation
 *  Derived from alsa-oss, Copyright (c) by Abramo Bagnara <abramo@alsa-project.org>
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
#include <limits.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "alsa-oss4-emul.h"

#define OSS_UNLIMITED_FRAGS 0x7fff

typedef struct {
	snd_pcm_t *pcm;
	snd_pcm_sw_params_t *sw_params;
	size_t frame_bytes;
	unsigned int channels;
	unsigned int rate;
	struct {
		snd_pcm_uframes_t period_size;
		snd_pcm_uframes_t buffer_size;
		snd_pcm_uframes_t boundary;
		snd_pcm_uframes_t appl_ptr;
		snd_pcm_uframes_t old_hw_ptr;
		size_t mmap_buffer_bytes;
		size_t mmap_period_bytes;
	} alsa;
	struct {
		snd_pcm_uframes_t period_size;   /* frames, power of two */
		unsigned int periods;
		snd_pcm_uframes_t buffer_size;   /* frames, power of two */
		unsigned long long bytes;        /* bytes transferred via read/write */
		unsigned long long hw_bytes;     /* frames seen by GETxPTR (name kept) */
		unsigned long long blocks_seen;
		unsigned long long boundary;
	} oss;
	unsigned int stopped : 1;
	void *mmap_buffer;
	size_t mmap_bytes;
	snd_pcm_channel_area_t *mmap_areas;
	snd_pcm_uframes_t mmap_advance;
	int xruns;
} oss_dsp_stream_t;

typedef struct {
	unsigned int channels;
	unsigned int rate;
	unsigned int oss_format;
	unsigned int fragshift;
	unsigned int maxfrags;
	int policy;
} oss_cfg_t;

typedef struct {
	int hwset;
	int nonblock;
	unsigned int channels;
	unsigned int rate;
	unsigned int oss_format;
	snd_pcm_format_t format;
	unsigned int fragshift;
	unsigned int maxfrags;
	unsigned int subdivision;
	int policy;                 /* SNDCTL_DSP_POLICY, -1 = unset */
	unsigned int poll_mask;     /* streams included by last poll_prepare */
	unsigned int play_vol;      /* SNDCTL_DSP_SETPLAYVOL, left | right << 8 */
	unsigned int rec_vol;
	void *vol_buf;              /* scratch for software volume on write() */
	size_t vol_cap;
	oss_dsp_stream_t streams[2];
} oss_dsp_t;

#define VOL_UNITY 0x6464        /* 100 % on both channels */

typedef struct fd {
	int fileno;
	oss_dsp_t *dsp;
	struct fd *next;
} fd_t;

static fd_t *pcm_fds = NULL;

static fd_t *look_for_fd(int fd)
{
	fd_t *r;
	for (r = pcm_fds; r; r = r->next)
		if (r->fileno == fd)
			return r;
	return NULL;
}

static inline oss_dsp_t *look_for_dsp(int fd)
{
	fd_t *x = look_for_fd(fd);
	return x ? x->dsp : NULL;
}

static void insert_fd(fd_t *x)
{
	x->next = pcm_fds;
	pcm_fds = x;
}

static void remove_fd(fd_t *x)
{
	fd_t **p;
	for (p = &pcm_fds; *p; p = &(*p)->next)
		if (*p == x) {
			*p = x->next;
			return;
		}
}

/* ------------------------------------------------------------------------ */
/* format tables                                                             */

static const struct { unsigned int oss; snd_pcm_format_t alsa; } fmt_tab[] = {
	{ AFMT_MU_LAW,     SND_PCM_FORMAT_MU_LAW },
	{ AFMT_A_LAW,      SND_PCM_FORMAT_A_LAW },
	{ AFMT_IMA_ADPCM,  SND_PCM_FORMAT_IMA_ADPCM },
	{ AFMT_U8,         SND_PCM_FORMAT_U8 },
	{ AFMT_S16_LE,     SND_PCM_FORMAT_S16_LE },
	{ AFMT_S16_BE,     SND_PCM_FORMAT_S16_BE },
	{ AFMT_S8,         SND_PCM_FORMAT_S8 },
	{ AFMT_U16_LE,     SND_PCM_FORMAT_U16_LE },
	{ AFMT_U16_BE,     SND_PCM_FORMAT_U16_BE },
	{ AFMT_MPEG,       SND_PCM_FORMAT_MPEG },
	{ AFMT_S32_LE,     SND_PCM_FORMAT_S32_LE },
	{ AFMT_S32_BE,     SND_PCM_FORMAT_S32_BE },
	{ AFMT_FLOAT,      SND_PCM_FORMAT_FLOAT },     /* OSS4: native-endian */
	{ AFMT_S24_LE,     SND_PCM_FORMAT_S24_LE },    /* 24 bit in 32 bit slot */
	{ AFMT_S24_BE,     SND_PCM_FORMAT_S24_BE },
	{ AFMT_S24_PACKED, SND_PCM_FORMAT_S24_3LE },
};
#define FMT_TAB_N (sizeof(fmt_tab) / sizeof(fmt_tab[0]))

/* what to fall back to when the requested format cannot be used */
static const unsigned int fmt_pref[] = {
	AFMT_S16_LE, AFMT_S32_LE, AFMT_S24_LE, AFMT_FLOAT, AFMT_S16_BE,
	AFMT_U8, AFMT_S24_PACKED, AFMT_S8, AFMT_U16_LE,
};

static snd_pcm_format_t oss_format_to_alsa(unsigned int format)
{
	size_t i;
	for (i = 0; i < FMT_TAB_N; i++)
		if (fmt_tab[i].oss == format)
			return fmt_tab[i].alsa;
	return SND_PCM_FORMAT_UNKNOWN;
}

static snd_pcm_uframes_t pow2_ceil(snd_pcm_uframes_t v)
{
	snd_pcm_uframes_t r = 1;
	while (r < v)
		r <<= 1;
	return r;
}

/* ------------------------------------------------------------------------ */
/* hardware / software parameters                                            */

/* OSS4 SNDCTL_DSP_POLICY 0..10: 0 = lowest latency, 10 = most buffering */
static const unsigned int policy_ms[11] = { 2, 4, 6, 10, 15, 20, 30, 45, 70, 100, 150 };

static void pick_periods(oss_dsp_t *dsp, oss_dsp_stream_t *str,
			 snd_pcm_uframes_t *period, unsigned int *periods)
{
	unsigned int rate = str->rate ? str->rate : dsp->rate;

	if (dsp->policy >= 0) {
		*period = (snd_pcm_uframes_t)rate * policy_ms[dsp->policy] / 1000;
		*periods = 4;
	} else if (dsp->fragshift > 0) {
		*period = (1UL << dsp->fragshift) / str->frame_bytes;
		*periods = (dsp->maxfrags && dsp->maxfrags < OSS_UNLIMITED_FRAGS)
			   ? dsp->maxfrags : 16;
	} else {
		snd_pcm_uframes_t p = 64;
		while (p * 2 <= rate / 32)
			p *= 2;
		*period = p;
		*periods = 4;
	}
	if (*period < 16)
		*period = 16;
	if (*periods < 2)
		*periods = 2;
}

static int oss_dsp_hw_params(oss_dsp_t *dsp)
{
	int k;

	dsp->format = oss_format_to_alsa(dsp->oss_format);
	if (dsp->format == SND_PCM_FORMAT_UNKNOWN)
		return -EINVAL;

	for (k = 0; k < 2; ++k) {
		oss_dsp_stream_t *str = &dsp->streams[k];
		snd_pcm_t *pcm = str->pcm;
		snd_pcm_hw_params_t *hw;
		unsigned int rate, channels;
		snd_pcm_format_t fmt;
		int err;

		if (!pcm)
			continue;
		snd_pcm_hw_params_alloca(&hw);
		err = snd_pcm_hw_params_any(pcm, hw);
		if (err < 0)
			return err;
		err = snd_pcm_hw_params_set_format(pcm, hw, dsp->format);
		if (err < 0)
			return err;
		channels = dsp->channels;
		err = snd_pcm_hw_params_set_channels_near(pcm, hw, &channels);
		if (err < 0)
			return err;
		rate = dsp->rate;
		err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL);
		if (err < 0)
			return err;

		/* provisional frame size, needed for fragment arithmetic */
		str->channels = channels;
		str->rate = rate;
		str->frame_bytes = snd_pcm_format_physical_width(dsp->format) * channels / 8;
		if (!str->frame_bytes)
			return -EINVAL;

		if (str->mmap_buffer) {
			snd_pcm_access_mask_t *mask;
			snd_pcm_uframes_t size;
			snd_pcm_access_mask_alloca(&mask);
			snd_pcm_access_mask_none(mask);
			snd_pcm_access_mask_set(mask, SND_PCM_ACCESS_MMAP_INTERLEAVED);
			err = snd_pcm_hw_params_set_access_mask(pcm, hw, mask);
			if (err < 0)
				return err;
			size = str->alsa.mmap_period_bytes / str->frame_bytes;
			err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &size, NULL);
			if (err < 0)
				return err;
			size = str->alsa.mmap_buffer_bytes / str->frame_bytes;
			err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &size);
			if (err < 0)
				return err;
		} else {
			snd_pcm_uframes_t period, buffer;
			unsigned int periods;
			err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
			if (err < 0)
				return err;
			pick_periods(dsp, str, &period, &periods);
			err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
			if (err < 0)
				return err;
			buffer = period * periods;
			/* a refusal here just leaves the driver's own choice */
			snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);
		}
		err = snd_pcm_hw_params(pcm, hw);
		if (err < 0)
			return err;

		/* read back what we really got */
		snd_pcm_hw_params_get_format(hw, &fmt);
		snd_pcm_hw_params_get_channels(hw, &channels);
		snd_pcm_hw_params_get_rate(hw, &rate, NULL);
		str->channels = channels;
		str->rate = rate;
		str->frame_bytes = snd_pcm_format_physical_width(fmt) * channels / 8;
		err = snd_pcm_hw_params_get_period_size(hw, &str->alsa.period_size, NULL);
		if (err < 0)
			return err;
		err = snd_pcm_hw_params_get_buffer_size(hw, &str->alsa.buffer_size);
		if (err < 0)
			return err;

		if (str->mmap_buffer) {
			str->oss.period_size = str->alsa.mmap_period_bytes / str->frame_bytes;
			str->oss.buffer_size = str->alsa.mmap_buffer_bytes / str->frame_bytes;
		} else {
			str->oss.buffer_size = pow2_ceil(str->alsa.buffer_size);
			str->oss.period_size = pow2_ceil(str->alsa.period_size);
		}
		if (!str->oss.period_size)
			str->oss.period_size = 1;
		str->oss.periods = str->oss.buffer_size / str->oss.period_size;
		if (!str->oss.periods)
			str->oss.periods = 1;

		free(str->mmap_areas);
		str->mmap_areas = NULL;
		if (str->mmap_buffer) {
			unsigned int c;
			unsigned int bps = snd_pcm_format_physical_width(fmt);
			str->mmap_areas = calloc(channels, sizeof(*str->mmap_areas));
			if (!str->mmap_areas)
				return -ENOMEM;
			for (c = 0; c < channels; c++) {
				str->mmap_areas[c].addr = str->mmap_buffer;
				str->mmap_areas[c].first = bps * c;
				str->mmap_areas[c].step = bps * channels;
			}
		}
		str->oss.hw_bytes = 0;
		str->oss.blocks_seen = 0;
		str->oss.boundary = (0x3fffffffULL / str->oss.buffer_size) * str->oss.buffer_size;
		str->alsa.appl_ptr = 0;
		str->alsa.old_hw_ptr = 0;
		str->mmap_advance = str->oss.period_size;

		/* publish the first stream's values */
		if (!(k == 1 && dsp->streams[0].pcm)) {
			dsp->channels = channels;
			dsp->rate = rate;
			dsp->format = fmt;
		}
	}
	return 0;
}

static int oss_dsp_sw_params(oss_dsp_t *dsp)
{
	int k;
	for (k = 0; k < 2; ++k) {
		oss_dsp_stream_t *str = &dsp->streams[k];
		snd_pcm_t *pcm = str->pcm;
		snd_pcm_sw_params_t *sw = str->sw_params;
		snd_pcm_uframes_t boundary;
		int err;

		if (!pcm)
			continue;
		err = snd_pcm_sw_params_current(pcm, sw);
		if (err < 0)
			return err;
		err = snd_pcm_sw_params_get_boundary(sw, &boundary);
		if (err < 0)
			return err;
		snd_pcm_sw_params_set_avail_min(pcm, sw, str->alsa.period_size);
		snd_pcm_sw_params_set_start_threshold(pcm, sw,
			str->stopped ? str->alsa.buffer_size + 1 : str->alsa.period_size);
		snd_pcm_sw_params_set_stop_threshold(pcm, sw,
			str->mmap_buffer ? boundary : str->alsa.buffer_size);
		err = snd_pcm_sw_params(pcm, sw);
		if (err < 0)
			return err;
		str->alsa.boundary = boundary;
	}
	return 0;
}

static int oss_dsp_params(oss_dsp_t *dsp)
{
	int err;
	dsp->hwset = 0;
	err = oss_dsp_hw_params(dsp);
	if (err < 0)
		return err;
	dsp->hwset = 1;
	err = oss_dsp_sw_params(dsp);
	if (err < 0)
		return err;
	return 0;
}

static void cfg_save(const oss_dsp_t *dsp, oss_cfg_t *c)
{
	c->channels = dsp->channels;
	c->rate = dsp->rate;
	c->oss_format = dsp->oss_format;
	c->fragshift = dsp->fragshift;
	c->maxfrags = dsp->maxfrags;
	c->policy = dsp->policy;
}

/* Re-apply parameters; on failure roll back to the previous good setup. */
static int dsp_reconfigure(oss_dsp_t *dsp, const oss_cfg_t *old)
{
	int err = oss_dsp_params(dsp);
	if (err < 0) {
		dsp->channels = old->channels;
		dsp->rate = old->rate;
		dsp->oss_format = old->oss_format;
		dsp->fragshift = old->fragshift;
		dsp->maxfrags = old->maxfrags;
		dsp->policy = old->policy;
		oss_dsp_params(dsp);
	}
	return err;
}

static unsigned int dsp_supported_formats(oss_dsp_t *dsp)
{
	unsigned int mask = 0;
	size_t i;
	for (i = 0; i < FMT_TAB_N; i++) {
		int k, ok = 1, any = 0;
		for (k = 0; k < 2; k++) {
			snd_pcm_hw_params_t *hw;
			snd_pcm_t *pcm = dsp->streams[k].pcm;
			if (!pcm)
				continue;
			any = 1;
			snd_pcm_hw_params_alloca(&hw);
			if (snd_pcm_hw_params_any(pcm, hw) < 0 ||
			    snd_pcm_hw_params_test_format(pcm, hw, fmt_tab[i].alsa) < 0)
				ok = 0;
		}
		if (any && ok)
			mask |= fmt_tab[i].oss;
	}
	return mask;
}

/* OSS semantics: SETFMT never fails for an unsupported format, it just
 * reports the format that is actually in effect. */
static int dsp_set_format(oss_dsp_t *dsp, unsigned int want)
{
	oss_cfg_t old;
	size_t i;
	int err;

	cfg_save(dsp, &old);
	dsp->oss_format = want;
	err = oss_dsp_params(dsp);
	if (err >= 0)
		return 0;
	for (i = 0; i < sizeof(fmt_pref) / sizeof(fmt_pref[0]); i++) {
		dsp->oss_format = fmt_pref[i];
		if (oss_dsp_params(dsp) >= 0)
			return 0;
	}
	dsp->oss_format = old.oss_format;
	dsp_reconfigure(dsp, &old);
	return err;
}

/* ------------------------------------------------------------------------ */
/* helpers                                                                   */

/*
 * Per-stream volume (SNDCTL_DSP_SETPLAYVOL/SETRECVOL).  ALSA has no per
 * stream hardware volume, so it is applied in software.  Channel 0 uses the
 * left value, channel 1 the right one, further channels the average.
 * Returns 0 if the format was handled.
 */
static int apply_gain(snd_pcm_format_t fmt, unsigned int ch, void *buf, size_t frames,
		      unsigned int vol)
{
	size_t n = frames * ch, i;
	unsigned int l = vol & 0xff, r = (vol >> 8) & 0xff, avg = (l + r) / 2;

	if (!ch)
		return -1;
#define LOOP(T, EXPR) do { T *p = buf; for (i = 0; i < n; i++) { \
		unsigned int c = (unsigned int)(i % ch); \
		unsigned int g = c == 0 ? l : c == 1 ? r : avg; \
		T v = p[i]; (void)v; p[i] = (EXPR); } } while (0)
	switch (fmt) {
	case SND_PCM_FORMAT_S16:
		LOOP(int16_t, (int16_t)((int32_t)v * (int32_t)g / 100));
		return 0;
	case SND_PCM_FORMAT_S32:
		LOOP(int32_t, (int32_t)((int64_t)v * (int64_t)g / 100));
		return 0;
	case SND_PCM_FORMAT_S24:     /* 24 bit in a 32 bit slot */
		LOOP(int32_t, (int32_t)((((int64_t)(int32_t)((uint32_t)v << 8) >> 8) * (int64_t)g / 100) & 0xffffff));
		return 0;
	case SND_PCM_FORMAT_FLOAT:
		LOOP(float, v * (float)g / 100.0f);
		return 0;
	case SND_PCM_FORMAT_S8:
		LOOP(int8_t, (int8_t)((int32_t)v * (int32_t)g / 100));
		return 0;
	case SND_PCM_FORMAT_U8:
		LOOP(uint8_t, (uint8_t)(128 + ((int32_t)v - 128) * (int32_t)g / 100));
		return 0;
	default:
		return -1;               /* other formats: volume is not applied */
	}
#undef LOOP
}

static int xrun_recover(oss_dsp_t *dsp, int k)
{
	snd_pcm_t *pcm = dsp->streams[k].pcm;
	switch (snd_pcm_state(pcm)) {
	case SND_PCM_STATE_XRUN:
		dsp->streams[k].xruns++;
		dsp->streams[k].alsa.appl_ptr = 0;
		dsp->streams[k].alsa.old_hw_ptr = 0;
		return snd_pcm_prepare(pcm);
	case SND_PCM_STATE_DRAINING:
		if (snd_pcm_stream(pcm) == SND_PCM_STREAM_CAPTURE)
			return snd_pcm_prepare(pcm);
		break;
	default:
		break;
	}
	return -EIO;
}

static int resume_recover(snd_pcm_t *pcm)
{
	int res;
	while ((res = snd_pcm_resume(pcm)) == -EAGAIN)
		sleep(1);
	if (!res)
		return 0;
	return snd_pcm_prepare(pcm);
}

static int drain_blocking(oss_dsp_t *dsp, snd_pcm_t *pcm)
{
	int err;
	if (dsp->nonblock)
		snd_pcm_nonblock(pcm, 0);
	err = snd_pcm_drain(pcm);
	if (dsp->nonblock)
		snd_pcm_nonblock(pcm, 1);
	return err;
}

static void stream_reset_counters(oss_dsp_stream_t *str)
{
	str->oss.bytes = 0;
	str->oss.hw_bytes = 0;
	str->oss.blocks_seen = 0;
	str->alsa.appl_ptr = 0;
	str->alsa.old_hw_ptr = 0;
	str->mmap_advance = str->oss.period_size;
}

static int stream_halt(oss_dsp_t *dsp, int k)
{
	oss_dsp_stream_t *str = &dsp->streams[k];
	int err;
	if (!str->pcm)
		return 0;
	err = snd_pcm_drop(str->pcm);
	if (err >= 0)
		err = snd_pcm_prepare(str->pcm);
	stream_reset_counters(str);
	return err;
}

/* hw_ptr (in frames, modulo boundary) derived from our own appl_ptr */
static snd_pcm_uframes_t calc_hw_ptr(oss_dsp_stream_t *str, snd_pcm_sframes_t avail, int playback)
{
	snd_pcm_uframes_t b = str->alsa.boundary ? str->alsa.boundary : 1;
	if (avail < 0)
		avail = 0;
	if ((snd_pcm_uframes_t)avail > str->alsa.buffer_size)
		avail = str->alsa.buffer_size;
	if (playback) {
		snd_pcm_uframes_t queued = str->alsa.buffer_size - avail;
		return (str->alsa.appl_ptr + b - queued % b) % b;
	}
	return (str->alsa.appl_ptr + avail) % b;
}

/* ------------------------------------------------------------------------ */
/* open / close                                                              */

int lib_oss_pcm_close(int fd)
{
	int result = 0, k;
	fd_t *xfd = look_for_fd(fd);
	oss_dsp_t *dsp;

	if (!xfd) {
		errno = EBADF;
		return -1;
	}
	dsp = xfd->dsp;
	for (k = 0; k < 2; ++k) {
		oss_dsp_stream_t *str = &dsp->streams[k];
		int err;
		if (!str->pcm) {
			if (str->sw_params)
				snd_pcm_sw_params_free(str->sw_params);
			continue;
		}
		/* let queued playback finish (the old code drained in non-blocking
		 * mode, which returns EAGAIN and then truncated the audio) */
		if (k == SND_PCM_STREAM_PLAYBACK && !str->mmap_buffer && str->oss.bytes) {
			snd_pcm_state_t st = snd_pcm_state(str->pcm);
			if (st == SND_PCM_STATE_RUNNING || st == SND_PCM_STATE_PREPARED ||
			    st == SND_PCM_STATE_DRAINING)
				drain_blocking(dsp, str->pcm);
		}
		err = snd_pcm_close(str->pcm);
		if (err < 0)
			result = err;
		if (str->sw_params)
			snd_pcm_sw_params_free(str->sw_params);
		if (str->mmap_buffer)
			munmap(str->mmap_buffer, str->mmap_bytes);
		free(str->mmap_areas);
	}
	remove_fd(xfd);
	free(dsp->vol_buf);
	free(dsp);
	free(xfd);
	if (result < 0) {
		errno = -result;
		result = -1;
	}
	close(fd);
	DEBUG("pcm close(%d) -> %d\n", fd, result);
	return result;
}

static int open_pcm(oss_dsp_t *dsp, const char *name, int nonblock, unsigned int streams)
{
	int k, result = -ENODEV;

	oss4_quiet_begin();
	for (k = 0; k < 2; ++k) {
		if (!(streams & (1U << k)))
			continue;
		result = snd_pcm_open(&dsp->streams[k].pcm, name, k, SND_PCM_NONBLOCK);
		DEBUG("alsa-oss4: snd_pcm_open(\"%s\", %s) -> %d%s%s\n", name,
		      k ? "capture" : "playback", result,
		      result < 0 ? " " : "", result < 0 ? snd_strerror(result) : "");
		if (result < 0) {
			dsp->streams[k].pcm = NULL;
			/* O_RDWR on a playback-only device: carry on without capture */
			if (k == SND_PCM_STREAM_CAPTURE && dsp->streams[0].pcm)
				result = 0;
			break;
		}
		if (!nonblock)
			snd_pcm_nonblock(dsp->streams[k].pcm, 0);
	}
	oss4_quiet_end();
	if (result < 0)
		for (k = 0; k < 2; ++k)
			if (dsp->streams[k].pcm) {
				snd_pcm_close(dsp->streams[k].pcm);
				dsp->streams[k].pcm = NULL;
			}
	return result;
}

int lib_oss_pcm_open(const char *file, int oflag)
{
	oss4_devpath_t dp;
	oss_dsp_t *dsp;
	fd_t *xfd;
	unsigned int streams, k;
	unsigned int format = AFMT_U8;
	int fd, result = -ENODEV;
	char name[96];
	const char *env;

	oss4_debug_init();
	if (oss4_parse_path(file, &dp) < 0 || dp.cls != OSS4_CLASS_PCM) {
		errno = ENOENT;
		return -1;
	}
	DEBUG("alsa-oss4: open(%s, 0x%x): index=%d%s card=%d device=%d\n", file, oflag,
	      dp.index, dp.has_index ? "" : " (default node)", dp.card, dp.device);
	switch (dp.type) {
	case OSS_DEVICE_DSPW:  format = AFMT_S16_LE; break;
	case OSS_DEVICE_AUDIO: format = AFMT_MU_LAW; break;
	default:               format = AFMT_U8; break;
	}
	switch (oflag & O_ACCMODE) {
	case O_RDONLY: streams = 1U << SND_PCM_STREAM_CAPTURE; break;
	case O_WRONLY: streams = 1U << SND_PCM_STREAM_PLAYBACK; break;
	case O_RDWR:   streams = (1U << SND_PCM_STREAM_PLAYBACK) | (1U << SND_PCM_STREAM_CAPTURE); break;
	default:       errno = EINVAL; return -1;
	}

	fd = oss4_open_dummy(oflag);
	if (fd < 0)
		return -1;
	xfd = calloc(1, sizeof(*xfd));
	dsp = calloc(1, sizeof(*dsp));
	if (!xfd || !dsp) {
		free(xfd);
		free(dsp);
		close(fd);
		errno = ENOMEM;
		return -1;
	}
	xfd->dsp = dsp;
	dsp->channels = 1;
	dsp->rate = 8000;
	dsp->oss_format = format;
	dsp->policy = -1;
	dsp->play_vol = dsp->rec_vol = VOL_UNITY;
	dsp->nonblock = !!(oflag & O_NONBLOCK);
	for (k = 0; k < 2; ++k)
		if (streams & (1U << k)) {
			result = snd_pcm_sw_params_malloc(&dsp->streams[k].sw_params);
			if (result < 0)
				goto _error;
		}

	/* 1. explicit user override */
	result = -ENODEV;
	env = getenv("ALSA_OSS_PCM_DEVICE");
	if (env && *env)
		result = open_pcm(dsp, env, dsp->nonblock, streams);
	/*
	 * 2. OSS4 device numbering -> ALSA card/device.  An explicit number
	 * (/dev/dsp0, /dev/dsp2, ...) selects the same engine that
	 * SNDCTL_AUDIOINFO reported with that index; a bare /dev/dsp is the
	 * system default and falls through to step 3/4.  Engines are
	 * single-direction, so the open is restricted to that direction.
	 */
	{
		int card = -1, dev = 0;
		unsigned int want = streams;
		if (result < 0 && dp.card >= 0) {
			card = oss4_card_nth(dp.card);
			if (card < 0)
				card = dp.card;
			dev = dp.device < 0 ? 0 : dp.device;
		} else if (result < 0 && dp.has_index) {
			oss4_dev_info_t di;
			if (oss4_enum_pcm(dp.index, &di) == 0) {
				/*
				 * Engines are single-direction, but applications open
				 * /dev/dsp0 for capture as well as playback (AeonWave's
				 * default node is 0).  Use every direction that the same
				 * physical ALSA device offers; fail only if it has none
				 * of the requested ones.
				 */
				unsigned int have = 0;
				int n = oss4_count_pcm(), i;
				for (i = 0; i < n; i++) {
					oss4_dev_info_t o;
					if (oss4_enum_pcm(i, &o) == 0 && o.card == di.card &&
					    o.device == di.device && o.ordinal == di.ordinal)
						have |= o.playback ? (1U << SND_PCM_STREAM_PLAYBACK)
								   : (1U << SND_PCM_STREAM_CAPTURE);
				}
				card = di.card;
				dev = di.device;
				want &= have;
				if (!want) {
					DEBUG("alsa-oss4: engine %d (%s) has no %s direction\n", dp.index,
					      di.playback ? "playback" : "capture",
					      di.playback ? "capture" : "playback");
					result = -EACCES;
					goto _error;
				}
			}
		}
		if (result < 0 && dp.has_index && card < 0 && dp.card < 0) {
			/* virtual engine (no hw cards visible): ALSA's default PCM */
			oss4_dev_info_t di2;
			if (oss4_enum_pcm(dp.index, &di2) == 0)
				result = open_pcm(dsp, "default", dsp->nonblock, want);
		}
		if (card >= 0) {
			/* shared access first so we do not lock out the sound server */
			if (want == (1U << SND_PCM_STREAM_PLAYBACK))
				snprintf(name, sizeof(name), "plug:dmix:CARD=%d,DEV=%d", card, dev);
			else if (want == (1U << SND_PCM_STREAM_CAPTURE))
				snprintf(name, sizeof(name), "plug:dsnoop:CARD=%d,DEV=%d", card, dev);
			else
				name[0] = 0;
			if (name[0])
				result = open_pcm(dsp, name, dsp->nonblock, want);
			if (result < 0) {
				snprintf(name, sizeof(name), "plughw:%d,%d", card, dev);
				result = open_pcm(dsp, name, dsp->nonblock, want);
			}
			if (result < 0)
				DEBUG("alsa-oss4: card %d device %d is not usable (busy?), "
				      "falling back to alsa.conf names / default\n", card, dev);
		}
	}
	/* 3. names from alsa.conf (dsp0, adsp0 ...) */
	if (result < 0) {
		const char *base = dp.type == OSS_DEVICE_DSPW ? "dspW" :
				   dp.type == OSS_DEVICE_AUDIO ? "audio" :
				   dp.type == OSS_DEVICE_ADSP ? "adsp" : "dsp";
		snprintf(name, sizeof(name), "%s%d", base, dp.index);
		result = open_pcm(dsp, name, dsp->nonblock, streams);
	}
	/* 4. default device */
	if (result < 0) {
		if (dp.index == 0)
			strcpy(name, "default");
		else
			snprintf(name, sizeof(name), "default:%d", dp.index);
		result = open_pcm(dsp, name, dsp->nonblock, streams);
		if (result < 0)
			goto _error;
	}
	result = oss_dsp_params(dsp);
	if (result < 0) {
		DEBUG("Error setting params: %d\n", result);
		goto _error;
	}
	xfd->fileno = fd;
	insert_fd(xfd);
	return fd;

_error:
	for (k = 0; k < 2; ++k) {
		if (dsp->streams[k].pcm)
			snd_pcm_close(dsp->streams[k].pcm);
		if (dsp->streams[k].sw_params)
			snd_pcm_sw_params_free(dsp->streams[k].sw_params);
	}
	free(dsp);
	free(xfd);
	close(fd);
	errno = result < 0 ? -result : ENODEV;
	return -1;
}

/* ------------------------------------------------------------------------ */
/* read / write                                                              */

ssize_t lib_oss_pcm_write(int fd, const void *buf, size_t n)
{
	ssize_t result;
	oss_dsp_t *dsp = look_for_dsp(fd);
	oss_dsp_stream_t *str;
	snd_pcm_t *pcm;
	snd_pcm_uframes_t frames;

	if (!dsp || !(pcm = dsp->streams[SND_PCM_STREAM_PLAYBACK].pcm) || !dsp->hwset) {
		errno = EBADF;
		return -1;
	}
	str = &dsp->streams[SND_PCM_STREAM_PLAYBACK];
	frames = n / str->frame_bytes;
	if (!frames)
		return 0;
	if (dsp->play_vol != VOL_UNITY && !str->mmap_buffer) {
		size_t bytes = frames * str->frame_bytes;
		if (bytes > dsp->vol_cap) {
			void *nb = realloc(dsp->vol_buf, bytes);
			if (nb) {
				dsp->vol_buf = nb;
				dsp->vol_cap = bytes;
			}
		}
		if (bytes <= dsp->vol_cap) {
			memcpy(dsp->vol_buf, buf, bytes);
			if (apply_gain(dsp->format, str->channels, dsp->vol_buf, frames, dsp->play_vol) == 0)
				buf = dsp->vol_buf;
		}
	}
again:
	result = snd_pcm_writei(pcm, buf, frames);
	if (result == -EPIPE) {
		if (!(result = xrun_recover(dsp, SND_PCM_STREAM_PLAYBACK)))
			goto again;
	} else if (result == -ESTRPIPE) {
		if (!(result = resume_recover(pcm)))
			goto again;
	}
	if (result < 0) {
		errno = -result;
		DEBUG("write(%d, %p, %ld) -> -1 (errno=%d)\n", fd, buf, (long)n, errno);
		return -1;
	}
	str->alsa.appl_ptr = (str->alsa.appl_ptr + result) % str->alsa.boundary;
	result *= str->frame_bytes;
	str->oss.bytes += result;
	DEBUG("alsa-oss4: write(%d, %ld bytes) -> %ld\n", fd, (long)n, (long)result);
	return result;
}

ssize_t lib_oss_pcm_read(int fd, void *buf, size_t n)
{
	ssize_t result;
	oss_dsp_t *dsp = look_for_dsp(fd);
	oss_dsp_stream_t *str;
	snd_pcm_t *pcm;
	snd_pcm_uframes_t frames;

	if (!dsp || !(pcm = dsp->streams[SND_PCM_STREAM_CAPTURE].pcm) || !dsp->hwset) {
		errno = EBADF;
		return -1;
	}
	str = &dsp->streams[SND_PCM_STREAM_CAPTURE];
	frames = n / str->frame_bytes;
	if (!frames)
		return 0;
again:
	result = snd_pcm_readi(pcm, buf, frames);
	if (result == -EPIPE) {
		if (!(result = xrun_recover(dsp, SND_PCM_STREAM_CAPTURE)))
			goto again;
	} else if (result == -ESTRPIPE) {
		if (!(result = resume_recover(pcm)))
			goto again;
	}
	if (result < 0) {
		errno = -result;
		DEBUG("read(%d, %p, %ld) -> -1 (errno=%d)\n", fd, buf, (long)n, errno);
		return -1;
	}
	str->alsa.appl_ptr = (str->alsa.appl_ptr + result) % str->alsa.boundary;
	if (dsp->rec_vol != VOL_UNITY)
		apply_gain(dsp->format, str->channels, buf, (size_t)result, dsp->rec_vol);
	result *= str->frame_bytes;
	str->oss.bytes += result;
	DEBUG("alsa-oss4: read(%d, %ld bytes) -> %ld\n", fd, (long)n, (long)result);
	return result;
}

/* ------------------------------------------------------------------------ */
/* mmap emulation (ALSA ring <-> flat application buffer)                    */

static void mmap_copy(oss_dsp_stream_t *str, snd_pcm_format_t fmt, int to_alsa,
		      const snd_pcm_channel_area_t *areas, snd_pcm_uframes_t ofs,
		      snd_pcm_uframes_t frames)
{
	/* the application buffer is flat: never run past its end */
	snd_pcm_uframes_t src = str->alsa.appl_ptr % str->oss.buffer_size;
	snd_pcm_uframes_t room = str->oss.buffer_size - src;
	if (frames > room)
		frames = room;
	if (to_alsa)
		snd_pcm_areas_copy(areas, ofs, str->mmap_areas, src, str->channels, frames, fmt);
	else
		snd_pcm_areas_copy(str->mmap_areas, src, areas, ofs, str->channels, frames, fmt);
}

static snd_pcm_uframes_t mmap_step(oss_dsp_stream_t *str, snd_pcm_format_t fmt, int to_alsa,
				   snd_pcm_uframes_t want)
{
	const snd_pcm_channel_area_t *areas;
	snd_pcm_uframes_t ofs, frames = want, done = 0;
	snd_pcm_uframes_t src_room = str->oss.buffer_size - str->alsa.appl_ptr % str->oss.buffer_size;
	snd_pcm_sframes_t c;

	if (frames > src_room)
		frames = src_room;
	if (snd_pcm_mmap_begin(str->pcm, &areas, &ofs, &frames) < 0 || !frames)
		return 0;
	mmap_copy(str, fmt, to_alsa, areas, ofs, frames);
	c = snd_pcm_mmap_commit(str->pcm, ofs, frames);
	if (c > 0) {
		done = (snd_pcm_uframes_t)c;
		str->alsa.appl_ptr = (str->alsa.appl_ptr + done) % str->alsa.boundary;
	}
	return done;
}

static void oss_dsp_mmap_update(oss_dsp_t *dsp, snd_pcm_stream_t stream, snd_pcm_sframes_t delay)
{
	oss_dsp_stream_t *str = &dsp->streams[stream];
	snd_pcm_t *pcm = str->pcm;
	snd_pcm_sframes_t err;
	snd_pcm_sframes_t size;

	if (stream == SND_PCM_STREAM_PLAYBACK) {
		if (delay < 0) {
			str->mmap_advance += -delay;
			if (str->mmap_advance > str->rate / 10)
				str->mmap_advance = str->rate / 10;
			err = snd_pcm_forward(pcm, -delay);
			if (err > 0)
				str->alsa.appl_ptr = (str->alsa.appl_ptr + err) % str->alsa.boundary;
			delay = 0;
		}
		/* throw away what we queued earlier and re-copy from the app buffer,
		 * so that changes the application made meanwhile are heard */
		err = snd_pcm_rewind(pcm, str->alsa.buffer_size);
		if (err < 0) {
			size = (snd_pcm_sframes_t)str->mmap_advance - delay;
		} else {
			str->alsa.appl_ptr = (str->alsa.appl_ptr + str->alsa.boundary -
					      (snd_pcm_uframes_t)err % str->alsa.boundary) %
					     str->alsa.boundary;
			size = str->mmap_advance;
		}
		while (size > 0) {
			snd_pcm_uframes_t d = mmap_step(str, dsp->format, 1, size);
			if (!d)
				break;
			size -= d;
		}
	} else {
		if (delay > (snd_pcm_sframes_t)str->alsa.buffer_size) {
			err = snd_pcm_forward(pcm, delay - str->alsa.buffer_size);
			if (err >= 0) {
				str->alsa.appl_ptr = (str->alsa.appl_ptr + err) % str->alsa.boundary;
				size = str->alsa.buffer_size;
			} else
				size = delay;
		} else
			size = delay;
		while (size > 0) {
			snd_pcm_uframes_t d = mmap_step(str, dsp->format, 0, size);
			if (!d)
				break;
			size -= d;
		}
	}
}

static void set_oss_mmap_avail_min(oss_dsp_stream_t *str, snd_pcm_t *pcm)
{
	snd_pcm_uframes_t hw = str->alsa.old_hw_ptr;
	snd_pcm_uframes_t next = hw - hw % str->oss.period_size + str->oss.period_size;
	snd_pcm_sframes_t diff = (snd_pcm_sframes_t)(next - str->alsa.appl_ptr);

	if (diff < 1)
		diff = 1;
	if ((snd_pcm_uframes_t)diff > str->alsa.buffer_size)
		diff = str->alsa.buffer_size;
	if (snd_pcm_sw_params_current(pcm, str->sw_params) >= 0) {
		snd_pcm_sw_params_set_avail_min(pcm, str->sw_params, diff);
		snd_pcm_sw_params(pcm, str->sw_params);
	}
}

void *lib_oss_pcm_mmap(void *addr ATTRIBUTE_UNUSED, size_t len, int prot,
		       int flags ATTRIBUTE_UNUSED, int fd, off_t offset ATTRIBUTE_UNUSED)
{
	int err;
	void *buf;
	oss_dsp_t *dsp = look_for_dsp(fd);
	oss_dsp_stream_t *str;
	size_t period_bytes, buffer_bytes;

	if (!dsp) {
		errno = EBADF;
		return MAP_FAILED;
	}
	switch (prot & (PROT_READ | PROT_WRITE)) {
	case PROT_READ:
		str = &dsp->streams[SND_PCM_STREAM_CAPTURE];
		break;
	case PROT_WRITE:
		str = &dsp->streams[SND_PCM_STREAM_PLAYBACK];
		break;
	case PROT_READ | PROT_WRITE:
		str = &dsp->streams[SND_PCM_STREAM_PLAYBACK];
		if (!str->pcm)
			str = &dsp->streams[SND_PCM_STREAM_CAPTURE];
		break;
	default:
		errno = EINVAL;
		return MAP_FAILED;
	}
	if (!str->pcm || !dsp->hwset) {
		errno = EBADF;
		return MAP_FAILED;
	}
	if (str->mmap_buffer) {
		errno = EBUSY;
		return MAP_FAILED;
	}
	period_bytes = str->oss.period_size * str->frame_bytes;
	buffer_bytes = str->oss.buffer_size * str->frame_bytes;
	if (len < period_bytes * 2) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	if (buffer_bytes > len)
		buffer_bytes = (len / period_bytes) * period_bytes;

	buf = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED)
		return MAP_FAILED;
	if (str == &dsp->streams[SND_PCM_STREAM_PLAYBACK])
		snd_pcm_format_set_silence(dsp->format, buf,
			len * 8 / snd_pcm_format_physical_width(dsp->format));
	str->mmap_buffer = buf;
	str->mmap_bytes = len;
	str->alsa.mmap_period_bytes = period_bytes;
	str->alsa.mmap_buffer_bytes = buffer_bytes;
	err = oss_dsp_params(dsp);
	if (err < 0) {
		str->mmap_buffer = NULL;
		str->mmap_bytes = 0;
		munmap(buf, len);
		oss_dsp_params(dsp);
		errno = -err;
		return MAP_FAILED;
	}
	DEBUG("mmap(%lu) -> %p\n", (unsigned long)len, buf);
	return buf;
}

int lib_oss_pcm_munmap(int fd, void *addr, size_t len ATTRIBUTE_UNUSED)
{
	oss_dsp_t *dsp = look_for_dsp(fd);
	oss_dsp_stream_t *str = NULL;
	void *buf;
	size_t sz;
	int k, err;

	if (!dsp) {
		errno = EBADF;
		return -1;
	}
	for (k = 0; k < 2; k++)
		if (dsp->streams[k].mmap_buffer == addr)
			str = &dsp->streams[k];
	if (!str) {
		errno = EINVAL;
		return -1;
	}
	buf = str->mmap_buffer;
	sz = str->mmap_bytes;
	str->mmap_buffer = NULL;
	str->mmap_bytes = 0;
	if (str->pcm)
		snd_pcm_drop(str->pcm);
	err = oss_dsp_params(dsp);
	munmap(buf, sz);
	if (err < 0) {
		errno = -err;
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* trigger                                                                   */

static int trigger_stream(oss_dsp_t *dsp, int k, int enable)
{
	oss_dsp_stream_t *str = &dsp->streams[k];
	snd_pcm_t *pcm = str->pcm;
	int err;

	if (!pcm)
		return 0;
	if (enable) {
		if (!str->stopped)
			return 0;
		str->stopped = 0;
		err = oss_dsp_sw_params(dsp);
		if (err < 0)
			return err;
		if (str->mmap_buffer && k == SND_PCM_STREAM_PLAYBACK) {
			snd_pcm_uframes_t left = str->alsa.buffer_size;
			while (left) {
				snd_pcm_uframes_t d = mmap_step(str, dsp->format, 1, left);
				if (!d)
					break;
				left -= d;
			}
		}
		if (snd_pcm_state(pcm) != SND_PCM_STATE_RUNNING) {
			err = snd_pcm_start(pcm);
			if (err < 0 && err != -EBADFD)
				return err;
		}
	} else {
		if (str->stopped)
			return 0;
		str->stopped = 1;
		err = snd_pcm_drop(pcm);
		if (err < 0)
			return err;
		err = oss_dsp_sw_params(dsp);
		if (err < 0)
			return err;
		err = snd_pcm_prepare(pcm);
		if (err < 0)
			return err;
		stream_reset_counters(str);
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* ioctl                                                                     */

static int prepare_state(oss_dsp_t *dsp, int k, snd_pcm_state_t *state)
{
	snd_pcm_t *pcm = dsp->streams[k].pcm;
	int err;
	*state = snd_pcm_state(pcm);
	if (*state == SND_PCM_STATE_XRUN) {
		err = xrun_recover(dsp, k);
		if (err < 0)
			return err;
		*state = snd_pcm_state(pcm);
	}
	if (*state == SND_PCM_STATE_SUSPENDED) {
		err = resume_recover(pcm);
		if (err < 0)
			return err;
		*state = snd_pcm_state(pcm);
	}
	return 0;
}

static int do_ptr_info(oss_dsp_t *dsp, int k, count_info *info)
{
	oss_dsp_stream_t *str = &dsp->streams[k];
	snd_pcm_t *pcm = str->pcm;
	snd_pcm_state_t state;
	snd_pcm_sframes_t delay = 0, avail;
	snd_pcm_uframes_t hw;
	long long diff;
	unsigned long long blocks_total, bper;
	int err;

	if (!pcm)
		return -EINVAL;
	err = prepare_state(dsp, k, &state);
	if (err < 0)
		return err;
	if (state == SND_PCM_STATE_RUNNING || state == SND_PCM_STATE_DRAINING) {
		snd_pcm_delay(pcm, &delay);
		if (str->mmap_buffer)
			oss_dsp_mmap_update(dsp, k, delay);
	}
	avail = snd_pcm_avail_update(pcm);
	hw = calc_hw_ptr(str, avail, k == SND_PCM_STREAM_PLAYBACK);
	diff = (long long)hw - (long long)str->alsa.old_hw_ptr;
	if (diff < 0)
		diff += str->alsa.boundary;
	str->oss.hw_bytes = (str->oss.hw_bytes + diff) % str->oss.boundary;
	str->alsa.old_hw_ptr = hw;
	info->bytes = (int)((str->oss.hw_bytes * str->frame_bytes) & 0x7fffffff);
	info->ptr = (int)((str->oss.hw_bytes % str->oss.buffer_size) * str->frame_bytes);
	bper = str->oss.boundary / str->oss.period_size;
	blocks_total = str->oss.hw_bytes / str->oss.period_size;
	info->blocks = (int)((blocks_total + bper - str->oss.blocks_seen) % bper);
	str->oss.blocks_seen = blocks_total;
	return 0;
}

static int do_space_info(oss_dsp_t *dsp, int k, audio_buf_info *info)
{
	oss_dsp_stream_t *str = &dsp->streams[k];
	snd_pcm_t *pcm = str->pcm;
	snd_pcm_state_t state;
	snd_pcm_sframes_t avail, delay;
	int err;

	if (!pcm)
		return -EINVAL;
	err = prepare_state(dsp, k, &state);
	if (err < 0)
		return err;
	if (state == SND_PCM_STATE_RUNNING ||
	    (k == SND_PCM_STREAM_PLAYBACK && state == SND_PCM_STATE_DRAINING)) {
		if (snd_pcm_delay(pcm, &delay) < 0)
			delay = 0;
		if (str->mmap_buffer)
			oss_dsp_mmap_update(dsp, k, delay);
	}
	avail = snd_pcm_avail_update(pcm);
	if (k == SND_PCM_STREAM_PLAYBACK) {
		if (avail < 0 || (snd_pcm_uframes_t)avail > str->oss.buffer_size)
			avail = str->oss.buffer_size;
	} else {
		if (avail < 0)
			avail = 0;
		if ((snd_pcm_uframes_t)avail > str->oss.buffer_size)
			avail = str->oss.buffer_size;
	}
	info->fragsize = str->oss.period_size * str->frame_bytes;
	info->fragstotal = str->oss.periods;
	info->bytes = avail * str->frame_bytes;
	info->fragments = avail / str->oss.period_size;
	return 0;
}

static int do_current_ptr(oss_dsp_t *dsp, int k, unsigned long cmd, void *arg)
{
	oss_dsp_stream_t *str = &dsp->streams[k];
	snd_pcm_t *pcm = str->pcm;
	snd_pcm_state_t state;
	snd_pcm_sframes_t delay = 0;
	oss4_count_t c;
	int err;

	if (!pcm)
		return -EINVAL;
	err = prepare_state(dsp, k, &state);
	if (err < 0)
		return err;
	if (state == SND_PCM_STATE_RUNNING || state == SND_PCM_STATE_DRAINING)
		if (snd_pcm_delay(pcm, &delay) < 0)
			delay = 0;
	if (delay < 0)
		delay = 0;
	memset(&c, 0, sizeof(c));
	{
		long long frames = (long long)(str->oss.bytes / str->frame_bytes);
		if (k == SND_PCM_STREAM_PLAYBACK) {
			c.samples = frames - delay;
			if (c.samples < 0)
				c.samples = 0;
		} else
			c.samples = frames + delay;
	}
	c.fifo_samples = (int)delay;
	oss4_copy_out(cmd, arg, &c, sizeof(c));
	return 0;
}

int lib_oss_pcm_ioctl(int fd, unsigned long cmd, void *arg)
{
	int result, err = 0, k, handled;
	oss_dsp_t *dsp = look_for_dsp(fd);
	oss_dsp_stream_t *str;
	snd_pcm_t *pcm;
	oss_cfg_t old;

	if (!dsp) {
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
	if (!arg && _IOC_DIR(cmd) != _IOC_NONE) {
		errno = EFAULT;
		return -1;
	}
	if (alsa_oss_debug && arg && _IOC_SIZE(cmd) == sizeof(int) && _IOC_DIR(cmd) != _IOC_NONE)
		DEBUG("alsa-oss4: ioctl(%d, %s, in=%d)\n", fd, oss4_ioctl_name(cmd), *(int *)arg);
	else
		DEBUG("alsa-oss4: ioctl(%d, %s)\n", fd, oss4_ioctl_name(cmd));

	switch (cmd) {
	case OSS_GETVERSION:
		*(int *)arg = OSS4_EMUL_VERSION;
		break;
	case SNDCTL_DSP_RESET:       /* == SNDCTL_DSP_HALT */
		if (!dsp->hwset) { err = -EIO; break; }
		result = 0;
		for (k = 0; k < 2; ++k) {
			err = stream_halt(dsp, k);
			if (err < 0)
				result = err;
		}
		err = result;
		break;
	case SNDCTL_DSP_SYNC:
		if (!dsp->hwset) { err = -EIO; break; }
		result = 0;
		for (k = 0; k < 2; ++k) {
			pcm = dsp->streams[k].pcm;
			if (!pcm)
				continue;
			if (k == SND_PCM_STREAM_PLAYBACK) {
				snd_pcm_state_t st = snd_pcm_state(pcm);
				if (st == SND_PCM_STATE_RUNNING || st == SND_PCM_STATE_PREPARED)
					err = drain_blocking(dsp, pcm);
				else
					err = 0;
			} else
				err = snd_pcm_drop(pcm);
			if (err >= 0 || err == -EPIPE)
				err = snd_pcm_prepare(pcm);
			if (err < 0)
				result = err;
			stream_reset_counters(&dsp->streams[k]);
		}
		err = result;
		break;
	case SNDCTL_DSP_SPEED:
		cfg_save(dsp, &old);
		if (*(int *)arg > 0) {
			dsp->rate = *(int *)arg;
			err = dsp_reconfigure(dsp, &old);
		}
		*(int *)arg = dsp->rate;
		break;
	case SNDCTL_DSP_STEREO:
		cfg_save(dsp, &old);
		dsp->channels = *(int *)arg ? 2 : 1;
		err = dsp_reconfigure(dsp, &old);
		*(int *)arg = dsp->channels - 1;
		break;
	case SNDCTL_DSP_CHANNELS:
		cfg_save(dsp, &old);
		if (*(int *)arg > 0) {
			dsp->channels = *(int *)arg;
			err = dsp_reconfigure(dsp, &old);
		}
		*(int *)arg = dsp->channels;
		break;
	case SNDCTL_DSP_SETFMT:
		if (*(int *)arg != AFMT_QUERY)
			err = dsp_set_format(dsp, *(unsigned int *)arg);
		*(int *)arg = dsp->oss_format;
		break;
	case SNDCTL_DSP_GETBLKSIZE:
		str = &dsp->streams[SND_PCM_STREAM_PLAYBACK];
		if (!str->pcm)
			str = &dsp->streams[SND_PCM_STREAM_CAPTURE];
		*(int *)arg = str->oss.period_size * str->frame_bytes;
		break;
	case SNDCTL_DSP_POST:
		break;
	case SNDCTL_DSP_SUBDIVIDE:
		dsp->subdivision = *(int *)arg < 1 ? 1 : *(int *)arg;
		break;
	case SNDCTL_DSP_SETFRAGMENT:
		cfg_save(dsp, &old);
		dsp->fragshift = *(int *)arg & 0xffff;
		if (dsp->fragshift < 4)
			dsp->fragshift = 4;
		dsp->maxfrags = ((*(unsigned int *)arg) >> 16) & 0xffff;
		if (dsp->maxfrags < 2)
			dsp->maxfrags = 2;
		dsp->policy = -1;
		err = dsp_reconfigure(dsp, &old);
		break;
	case SNDCTL_DSP_GETFMTS:
		*(int *)arg = (int)dsp_supported_formats(dsp);
		break;
	case SNDCTL_DSP_NONBLOCK:
		return lib_oss_pcm_nonblock(fd, 1);
	case SNDCTL_DSP_GETCAPS:
		result = DSP_CAP_REALTIME | DSP_CAP_TRIGGER | DSP_CAP_MMAP | 1;
		if (dsp->streams[SND_PCM_STREAM_PLAYBACK].pcm)
			result |= PCM_CAP_OUTPUT;
		if (dsp->streams[SND_PCM_STREAM_CAPTURE].pcm)
			result |= PCM_CAP_INPUT;
		if (dsp->streams[SND_PCM_STREAM_PLAYBACK].pcm &&
		    dsp->streams[SND_PCM_STREAM_CAPTURE].pcm)
			result |= DSP_CAP_DUPLEX;
		*(int *)arg = result;
		break;
	case SNDCTL_DSP_GETTRIGGER:
		result = 0;
		pcm = dsp->streams[SND_PCM_STREAM_PLAYBACK].pcm;
		if (pcm && !dsp->streams[SND_PCM_STREAM_PLAYBACK].stopped)
			result |= PCM_ENABLE_OUTPUT;
		pcm = dsp->streams[SND_PCM_STREAM_CAPTURE].pcm;
		if (pcm && !dsp->streams[SND_PCM_STREAM_CAPTURE].stopped)
			result |= PCM_ENABLE_INPUT;
		*(int *)arg = result;
		break;
	case SNDCTL_DSP_SETTRIGGER:
		result = *(int *)arg;
		err = trigger_stream(dsp, SND_PCM_STREAM_CAPTURE, !!(result & PCM_ENABLE_INPUT));
		if (err >= 0)
			err = trigger_stream(dsp, SND_PCM_STREAM_PLAYBACK, !!(result & PCM_ENABLE_OUTPUT));
		break;
	case SNDCTL_DSP_GETISPACE:
		err = do_space_info(dsp, SND_PCM_STREAM_CAPTURE, arg);
		break;
	case SNDCTL_DSP_GETOSPACE:
		err = do_space_info(dsp, SND_PCM_STREAM_PLAYBACK, arg);
		break;
	case SNDCTL_DSP_GETIPTR:
		err = do_ptr_info(dsp, SND_PCM_STREAM_CAPTURE, arg);
		break;
	case SNDCTL_DSP_GETOPTR:
		err = do_ptr_info(dsp, SND_PCM_STREAM_PLAYBACK, arg);
		break;
	case SNDCTL_DSP_GETODELAY: {
		snd_pcm_sframes_t delay = 0;
		snd_pcm_state_t state;
		pcm = dsp->streams[SND_PCM_STREAM_PLAYBACK].pcm;
		if (!pcm) { err = -EINVAL; break; }
		state = snd_pcm_state(pcm);
		if (state == SND_PCM_STATE_RUNNING || state == SND_PCM_STATE_DRAINING)
			if (snd_pcm_delay(pcm, &delay) < 0 || delay < 0)
				delay = 0;
		*(int *)arg = (int)(delay * dsp->streams[SND_PCM_STREAM_PLAYBACK].frame_bytes);
		break;
	}
	case SNDCTL_DSP_SETDUPLEX:
		break;
	case SOUND_PCM_READ_RATE:
		*(int *)arg = dsp->rate;
		break;
	case SOUND_PCM_READ_CHANNELS:
		*(int *)arg = dsp->channels;
		break;
	case SOUND_PCM_READ_BITS:
		*(int *)arg = snd_pcm_format_width(dsp->format);
		break;
	case SNDCTL_DSP_MAPINBUF:
	case SNDCTL_DSP_MAPOUTBUF:
	case SNDCTL_DSP_SETSYNCRO:
	case SOUND_PCM_READ_FILTER:
	case SOUND_PCM_WRITE_FILTER:
		err = -EINVAL;
		break;
	default:
		if (_IOC_TYPE(cmd) != 'P') {
			err = -ENOTTY;
			break;
		}
		switch (_IOC_NR(cmd)) {
		case OSS4_P_GETERROR: {
			oss4_errinfo_t e;
			memset(&e, 0, sizeof(e));
			e.play_underruns = dsp->streams[SND_PCM_STREAM_PLAYBACK].xruns;
			e.rec_overruns = dsp->streams[SND_PCM_STREAM_CAPTURE].xruns;
			e.play_errorcount = e.play_underruns;
			e.rec_errorcount = e.rec_overruns;
			dsp->streams[0].xruns = dsp->streams[1].xruns = 0;
			oss4_copy_out(cmd, arg, &e, sizeof(e));
			break;
		}
		case OSS4_P_COOKEDMODE:
			break;                      /* we are always "cooked" */
		case OSS4_P_SILENCE:
		case OSS4_P_SKIP:
			err = stream_halt(dsp, SND_PCM_STREAM_PLAYBACK);
			break;
		case OSS4_P_HALT_INPUT:
			err = stream_halt(dsp, SND_PCM_STREAM_CAPTURE);
			break;
		case OSS4_P_HALT_OUTPUT:
			if (_IOC_DIR(cmd) != _IOC_NONE)   /* SNDCTL_DSP_LOW_WATER */
				break;
			err = stream_halt(dsp, SND_PCM_STREAM_PLAYBACK);
			break;
		case OSS4_P_CURRENT_IPTR:
			err = do_current_ptr(dsp, SND_PCM_STREAM_CAPTURE, cmd, arg);
			break;
		case OSS4_P_CURRENT_OPTR:
			err = do_current_ptr(dsp, SND_PCM_STREAM_PLAYBACK, cmd, arg);
			break;
		case OSS4_P_POLICY: {
			int p = *(int *)arg;
			if (p < 0 || p > 10) { err = -EINVAL; break; }
			cfg_save(dsp, &old);
			dsp->policy = p;
			dsp->fragshift = dsp->maxfrags = 0;
			err = dsp_reconfigure(dsp, &old);
			break;
		}
		case OSS4_P_GETCHANNELMASK:
			*(int *)arg = dsp->channels > 2
				? (DSP_BIND_FRONT | DSP_BIND_SURR | DSP_BIND_CENTER_LFE)
				: DSP_BIND_FRONT;
			break;
		case OSS4_P_BIND_CHANNEL:
			*(int *)arg = DSP_BIND_FRONT;
			break;
		case OSS4_P_CHNORDER:
			if (_IOC_DIR(cmd) & _IOC_WRITE) {
				if (*(unsigned long long *)arg != OSS4_CHNORDER_NORMAL) {
					err = -EINVAL;
					break;
				}
			}
			*(unsigned long long *)arg = OSS4_CHNORDER_NORMAL;
			break;
		case OSS4_P_GETPLAYVOL:         /* also SETPLAYVOL */
		case OSS4_P_GETRECVOL: {        /* also SETRECVOL */
			int rec = _IOC_NR(cmd) == OSS4_P_GETRECVOL;
			unsigned int *vp = rec ? &dsp->rec_vol : &dsp->play_vol;
			if (!dsp->streams[rec ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK].pcm) {
				err = -EINVAL;
				break;
			}
			if (_IOC_DIR(cmd) & _IOC_WRITE) {     /* SET: left | right << 8 */
				unsigned int v = *(unsigned int *)arg;
				if ((v & 0xff) > 100 || ((v >> 8) & 0xff) > 100) {
					err = -EINVAL;
					break;
				}
				*vp = (v & 0xff) | (((v >> 8) & 0xff) << 8);
			}
			*(int *)arg = (int)*vp;
			break;
		}
		case OSS4_P_SYNCGROUP:
		case OSS4_P_SYNCSTART:
			err = -EINVAL;
			break;
		default:
			err = -ENOTTY;
			break;
		}
		break;
	}
	if (err >= 0) {
		if (alsa_oss_debug && arg && _IOC_SIZE(cmd) == sizeof(int) && (_IOC_DIR(cmd) & _IOC_READ))
			DEBUG("alsa-oss4:   -> ok, out=%d (0x%x)\n", *(int *)arg, *(unsigned *)arg);
		return 0;
	}
	DEBUG("alsa-oss4:   -> FAILED: %s\n", snd_strerror(err));
	errno = -err;
	return -1;
}

int lib_oss_pcm_nonblock(int fd, int nonblock)
{
	oss_dsp_t *dsp = look_for_dsp(fd);
	int k;

	if (!dsp) {
		errno = EBADF;
		return -1;
	}
	dsp->nonblock = !!nonblock;
	for (k = 0; k < 2; ++k) {
		snd_pcm_t *pcm = dsp->streams[k].pcm;
		int err;
		if (!pcm)
			continue;
		err = snd_pcm_nonblock(pcm, nonblock);
		if (err < 0) {
			errno = -err;
			return -1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* poll                                                                      */

int lib_oss_pcm_poll_fds(int fd)
{
	oss_dsp_t *dsp = look_for_dsp(fd);
	int k, total = 0;

	if (!dsp) {
		errno = EBADF;
		return -1;
	}
	for (k = 0; k < 2; ++k) {
		int n;
		if (!dsp->streams[k].pcm)
			continue;
		n = snd_pcm_poll_descriptors_count(dsp->streams[k].pcm);
		if (n < 0) {
			errno = -n;
			return -1;
		}
		total += n;
	}
	return total;
}

int lib_oss_pcm_poll_prepare(int fd, int events, struct pollfd *ufds)
{
	oss_dsp_t *dsp = look_for_dsp(fd);
	int k, result = 0;

	if (!dsp) {
		errno = EBADF;
		return -1;
	}
	dsp->poll_mask = 0;
	for (k = 0; k < 2; ++k) {
		oss_dsp_stream_t *str = &dsp->streams[k];
		int count, err;
		if (!str->pcm)
			continue;
		if (k == SND_PCM_STREAM_PLAYBACK && !(events & POLLOUT))
			continue;
		if (k == SND_PCM_STREAM_CAPTURE && !(events & POLLIN))
			continue;
		if (str->mmap_buffer)
			set_oss_mmap_avail_min(str, str->pcm);
		/*
		 * OSS starts capturing on the first read *or poll*.  ALSA does not,
		 * so a prepared capture stream would never become readable and the
		 * application would wait forever.  Respect an explicit trigger-off.
		 */
		if (k == SND_PCM_STREAM_CAPTURE && !str->stopped &&
		    snd_pcm_state(str->pcm) == SND_PCM_STATE_PREPARED) {
			int serr = snd_pcm_start(str->pcm);
			DEBUG("alsa-oss4: poll on idle capture stream: started it (%s)\n",
			      serr < 0 ? snd_strerror(serr) : "ok");
		}
		count = snd_pcm_poll_descriptors_count(str->pcm);
		if (count < 0) {
			errno = -count;
			return -1;
		}
		err = snd_pcm_poll_descriptors(str->pcm, ufds, count);
		if (err < 0) {
			errno = -err;
			return -1;
		}
		ufds += count;
		result += count;
		dsp->poll_mask |= 1U << k;
	}
	return result;
}

int lib_oss_pcm_poll_result(int fd, struct pollfd *ufds)
{
	oss_dsp_t *dsp = look_for_dsp(fd);
	int k, result = 0;

	if (!dsp) {
		errno = EBADF;
		return -1;
	}
	for (k = 0; k < 2; ++k) {
		snd_pcm_t *pcm = dsp->streams[k].pcm;
		unsigned short revents;
		int count, err;
		if (!pcm || !(dsp->poll_mask & (1U << k)))
			continue;
		count = snd_pcm_poll_descriptors_count(pcm);
		if (count < 0) {
			errno = -count;
			return -1;
		}
		err = snd_pcm_poll_descriptors_revents(pcm, ufds, count, &revents);
		if (err < 0) {
			errno = -err;
			return -1;
		}
		DEBUG("alsa-oss4: poll_result %s: state=%s revents=0x%x avail=%ld\n",
		      k ? "capture" : "playback", snd_pcm_state_name(snd_pcm_state(pcm)), revents,
		      (long)snd_pcm_avail_update(pcm));
		/* OSS reports an underrun/overrun as "ready"; the next read/write
		 * restarts the stream.  Do not leak POLLERR to the application. */
		if (revents & (POLLERR | POLLNVAL)) {
			snd_pcm_state_t st = snd_pcm_state(pcm);
			if (st == SND_PCM_STATE_XRUN || st == SND_PCM_STATE_SUSPENDED) {
				if (st == SND_PCM_STATE_XRUN)
					xrun_recover(dsp, k);
				else
					resume_recover(pcm);
				revents = k == SND_PCM_STREAM_PLAYBACK ? POLLOUT : POLLIN;
			}
		}
		if (revents & (POLLNVAL | POLLERR))
			result |= OSS_WAIT_EVENT_ERROR;
		if (revents & POLLIN)
			result |= OSS_WAIT_EVENT_READ;
		if (revents & POLLOUT)
			result |= OSS_WAIT_EVENT_WRITE;
		ufds += count;
	}
	return result;
}
