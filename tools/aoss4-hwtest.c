/*
 * aoss4-hwtest - standalone check of OSS4 emulation against REAL devices.
 *
 * Single file, needs only the OSS4 header:
 *     gcc -Iinclude tools/aoss4-hwtest.c -o aoss4-hwtest -lm -ldl
 * Run under the preload:
 *     aoss4 ./aoss4-hwtest [-v] [-t] [-e N] [-p|-c]
 *
 *   -v     verbose        -t   play a quiet 440 Hz tone (default: silence)
 *   -e N   only engine N  -p   playback engines only   -c   capture only
 *
 * For every engine it checks the naming contract used by applications
 * (AUDIOINFO name = CARDINFO short + long + " pcmN"), opens it in its own
 * direction, negotiates 16 bit / 2 ch / 48 kHz, and then plays 0.5 s or
 * polls + reads capture data, reporting timings and poll details.
 * A busy or absent device is a WARN, not a failure.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include "oss4-compat.h"

#define IOC_SYSINFO   _SIOR('X', 1, oss4_sysinfo_t)
#define IOC_AUDIOINFO _SIOWR('X', 13, oss4_audioinfo_t)
#define IOC_CARDINFO  _SIOWR('X', 11, oss4_card_info_t)
#define IOC_HALT_IN   _SIO('P', 33)

static int n_pass, n_warn, n_fail, verbose, tone;

#define PASS(...) do { n_pass++; if (verbose) { printf("    ok:   " __VA_ARGS__); putchar('\n'); } } while (0)
#define WARN(...) do { n_warn++; printf("    WARN: " __VA_ARGS__); putchar('\n'); } while (0)
#define FAIL(...) do { n_fail++; printf("    FAIL: " __VA_ARGS__); putchar('\n'); } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int preload_active(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[1024];
	int r = 0;
	if (!f) return -1;
	while (fgets(l, sizeof l, f)) if (strstr(l, "libaoss4")) { r = 1; break; }
	fclose(f);
	return r;
}

/* Which libaoss4 is really loaded?  A stale installed copy is a classic cause of
 * "I rebuilt but nothing changed". */
static void show_library(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[1024], path[1024] = "";
	const char *stamp = dlsym(RTLD_DEFAULT, "aoss4_build_stamp");
	struct stat st;

	if (f) {
		while (fgets(l, sizeof l, f)) {
			char *p = strstr(l, "libaoss4");
			if (p) {
				char *start = strchr(l, '/');
				if (start) { snprintf(path, sizeof path, "%s", start); path[strcspn(path, "\n")] = 0; }
				break;
			}
		}
		fclose(f);
	}
	printf("libaoss4 loaded from: %s\n", path[0] ? path : "(unknown)");
	if (path[0] && stat(path, &st) == 0) {
		char tb[64];
		strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", localtime(&st.st_mtime));
		printf("  file modified: %s\n", tb);
	}
	if (stamp) printf("  build: %s\n", stamp);
	else printf("  build: no stamp - this is an OLD libaoss4 (before the capture-poll fix); "
		    "run 'cmake --install' again\n");
}

/* Errors that mean "the device is simply not usable right now" */
static int soft_error(int e)
{
	return e == EBUSY || e == ENODEV || e == EIO || e == ENXIO || e == EINVAL || e == EAGAIN;
}

static void test_playback(const char *path)
{
	int fd = open(path, O_WRONLY | O_NONBLOCK), v, e = errno;
	audio_buf_info bi;
	double t0, dt;
	int frames = 24000, done = 0, i;

	if (fd < 0) {
		if (soft_error(e)) WARN("open(%s) O_WRONLY: %s (busy or unavailable)", path, strerror(e));
		else FAIL("open(%s) O_WRONLY: %s", path, strerror(e));
		return;
	}
	PASS("open(%s) O_WRONLY", path);
	if (fcntl(fd, F_SETFL, 0) < 0) FAIL("fcntl(F_SETFL, 0): %s", strerror(errno));
	else if (fcntl(fd, F_GETFL) & O_NONBLOCK) FAIL("O_NONBLOCK still set after F_SETFL(0)");
	else PASS("fcntl switched to blocking");

	v = AFMT_S16_LE; ioctl(fd, SNDCTL_DSP_SETFMT, &v);
	if (v != AFMT_S16_LE) WARN("S16_LE not available, got format 0x%x", v);
	v = 2;     ioctl(fd, SNDCTL_DSP_CHANNELS, &v);
	int ch = v;
	v = 48000; ioctl(fd, SNDCTL_DSP_SPEED, &v);
	int rate = v;
	printf("    negotiated: %d ch @ %d Hz\n", ch, rate);
	if (ch < 1 || rate < 8000) { FAIL("implausible parameters"); close(fd); return; }
	if (ch > 2) { WARN("device wants %d channels, playing silence/tone on first two only", ch); }

	if (ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) < 0) FAIL("GETOSPACE: %s", strerror(errno));
	else {
		if (bi.fragsize <= 0 || bi.fragstotal < 2 || bi.bytes <= 0) FAIL("bad GETOSPACE %d/%d/%d", bi.fragsize, bi.fragstotal, bi.bytes);
		else PASS("GETOSPACE fragsize=%d fragstotal=%d bytes=%d", bi.fragsize, bi.fragstotal, bi.bytes);
	}

	frames = rate / 2;
	t0 = now();
	while (done < frames) {
		int n = frames - done > 4800 ? 4800 : frames - done, c;
		short *tmp = malloc((size_t)n * ch * sizeof(short));
		for (i = 0; i < n; i++)
			for (c = 0; c < ch; c++)
				tmp[i * ch + c] = tone && c < 2 ? (short)(3000 * sin(2 * M_PI * 440.0 * (done + i) / rate)) : 0;
		ssize_t w = write(fd, tmp, (size_t)n * ch * sizeof(short));
		free(tmp);
		if (w < 0) { FAIL("write: %s", strerror(errno)); break; }
		if (w == 0) { FAIL("write returned 0"); break; }
		done += (int)(w / (ch * (int)sizeof(short)));
	}
	if (done >= frames) {
		dt = now() - t0;
		if (ioctl(fd, SNDCTL_DSP_SYNC, 0) < 0) WARN("SYNC: %s", strerror(errno));
		dt = now() - t0;
		printf("    wrote %d frames (%.2f s of audio) in %.2f s\n", done, (double)done / rate, dt);
		if (dt < 0.25) WARN("finished far faster than real time (%.2f s): device may not be consuming audio", dt);
		else if (dt > 2.0) WARN("took %.2f s for 0.5 s of audio", dt);
		else PASS("playback paced in real time");
	}
	if (close(fd) < 0) FAIL("close: %s", strerror(errno));
}

static void test_capture(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK), v, e = errno, rc;
	short buf[2048];
	struct pollfd p;
	double t0;
	ssize_t r;

	if (fd < 0) {
		if (soft_error(e)) WARN("open(%s) O_RDONLY: %s (busy or unavailable)", path, strerror(e));
		else FAIL("open(%s) O_RDONLY: %s", path, strerror(e));
		return;
	}
	PASS("open(%s) O_RDONLY", path);
	fcntl(fd, F_SETFL, 0);
	v = AFMT_S16_LE; ioctl(fd, SNDCTL_DSP_SETFMT, &v);
	v = 1;     ioctl(fd, SNDCTL_DSP_CHANNELS, &v);
	int ch = v;
	v = 48000; ioctl(fd, SNDCTL_DSP_SPEED, &v);
	printf("    negotiated: %d ch @ %d Hz\n", ch, v);

	/* idle capture stream, as after a stop: poll must start it (OSS semantics) */
	if (ioctl(fd, IOC_HALT_IN, 0) < 0) WARN("HALT_INPUT: %s", strerror(errno));
	p.fd = fd; p.events = POLLIN; p.revents = 0;
	t0 = now();
	rc = poll(&p, 1, 3000);
	printf("    poll(POLLIN) on idle stream: rc=%d revents=0x%x after %.3f s\n", rc, p.revents, now() - t0);
	if (rc == 1 && (p.revents & POLLIN)) PASS("idle capture became readable");
	else if (rc == 0) FAIL("idle capture never became readable (3 s) - capture not started by poll?");
	else FAIL("poll rc=%d revents=0x%x", rc, p.revents);

	memset(buf, 0, sizeof buf);   /* ALSA's null plugin leaves capture buffers untouched */
	r = read(fd, buf, sizeof buf);
	if (r <= 0) FAIL("read: %zd (%s)", r, r < 0 ? strerror(errno) : "eof");
	else {
		int i, peak = 0, n = (int)(r / sizeof(short));
		for (i = 0; i < n; i++) if (abs(buf[i]) > peak) peak = abs(buf[i]);
		PASS("read %zd bytes, peak amplitude %d", r, peak);
	}
	if (close(fd) < 0) FAIL("close: %s", strerror(errno));
}

int main(int argc, char **argv)
{
	oss4_sysinfo_t si;
	int ctl, i, only = -1, want_play = 1, want_cap = 1, pre;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) verbose = 1;
		else if (!strcmp(argv[i], "-t")) tone = 1;
		else if (!strcmp(argv[i], "-p")) want_cap = 0;
		else if (!strcmp(argv[i], "-c")) want_play = 0;
		else if (!strcmp(argv[i], "-e") && i + 1 < argc) only = atoi(argv[++i]);
		else { fprintf(stderr, "usage: aoss4-hwtest [-v] [-t] [-e N] [-p|-c]\n"); return 2; }
	}
	pre = preload_active();
	printf("aoss4 preloaded: %s\n", pre == 1 ? "yes" : "NO - run as: aoss4 ./aoss4-hwtest");
	if (pre == 0) return 2;
	show_library();

	ctl = open("/dev/mixer0", O_RDWR);
	if (ctl < 0) ctl = open("/dev/mixer", O_RDWR);
	if (ctl < 0) { printf("cannot open /dev/mixer0: %s\n", strerror(errno)); return 1; }
	memset(&si, 0, sizeof si);
	if (ioctl(ctl, IOC_SYSINFO, &si) < 0) { printf("SYSINFO failed: %s\n", strerror(errno)); return 1; }
	printf("%d card(s), %d engine(s), version 0x%06x\n\n", si.numcards, si.numaudios, si.versionnum);
	if (si.versionnum < 0x040000) FAIL("version %x is below OSS4", si.versionnum);

	for (i = 0; i < si.numaudios; i++) {
		oss4_audioinfo_t ai;
		oss4_card_info_t ci;
		char devname[256], path[48];
		int c, matched = -1, play;

		if (only >= 0 && i != only) continue;
		memset(&ai, 0, sizeof ai);
		ai.dev = i;
		if (ioctl(ctl, IOC_AUDIOINFO, &ai) < 0) { printf("[%d] AUDIOINFO: %s\n", i, strerror(errno)); FAIL("AUDIOINFO"); continue; }
		play = !!(ai.caps & PCM_CAP_OUTPUT);
		printf("[%d] %s  (%s)\n", i, ai.name, play ? "playback" : "capture");

		/* naming contract */
		for (c = 0; c < si.numcards; c++) {
			memset(&ci, 0, sizeof ci);
			ci.card = c;
			if (ioctl(ctl, IOC_CARDINFO, &ci) < 0) continue;
			snprintf(devname, sizeof devname, "%s %s", ci.shortname, ci.longname);
			if (!strncmp(ai.name, devname, strlen(devname))) { matched = c; break; }
		}
		if (matched < 0) FAIL("name does not start with any CARDINFO name");
		else {
			const char *iface = ai.name + strlen(devname) + 1;
			char want[16];
			snprintf(want, sizeof want, "pcm%d", i);
			if (strcmp(iface, want)) FAIL("interface '%s', expected '%s'", iface, want);
			else PASS("name -> card %d, interface %s", matched, iface);
		}
		if (!!(ai.caps & PCM_CAP_OUTPUT) == !!(ai.caps & PCM_CAP_INPUT)) FAIL("caps 0x%x are not single-direction", ai.caps);
		if (!ai.enabled) { WARN("engine disabled"); continue; }

		snprintf(path, sizeof path, "/dev/%s", ai.devnode);
		if (play && want_play) test_playback(path);
		else if (!play && want_cap) test_capture(path);
		fflush(stdout);
	}
	close(ctl);
	printf("\nsummary: %d passed, %d warnings, %d failures\n", n_pass, n_warn, n_fail);
	return n_fail ? 1 : 0;
}
