/*
 * oss4_selftest.c - exercises the emulation through the plain OSS API.
 * Run with LD_PRELOAD=libaoss4.so and an ALSA config that maps PCMs to the
 * "null" plugin (see asoundrc.in), so that no sound hardware is required.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

#include "oss4-compat.h"

static int failures, checks;

/*
 * The test must never touch real sound hardware, so it sets up its own
 * environment: ALSA gets a config that routes every PCM to the "null" plugin,
 * and aoss4 is told to hide all hardware cards.  Run oss4_hwtest to test
 * real devices.
 */
static char conf_path[64];
static void rm_conf(void) { if (conf_path[0]) unlink(conf_path); }

static void hermetic_setup(void)
{
	static const char conf[] =
		"pcm.!default { type plug; slave.pcm \"nul\" }\n"
		"pcm.dsp0  { type plug; slave.pcm \"nul\" }\n"
		"pcm.adsp0 { type plug; slave.pcm \"nul\" }\n"
		"pcm.nul   { type null }\n";
	int fd;

	snprintf(conf_path, sizeof conf_path, "/tmp/aoss4-test-XXXXXX");
	fd = mkstemp(conf_path);
	if (fd < 0) { perror("mkstemp"); exit(2); }
	if (write(fd, conf, sizeof conf - 1) != (ssize_t)sizeof conf - 1) { perror("write"); exit(2); }
	close(fd);
	atexit(rm_conf);
	setenv("ALSA_CONFIG_PATH", conf_path, 1);
	setenv("AOSS4_NO_HW", "1", 1);
}

#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: %s (errno=%d %s)\n", __FILE__, __LINE__, #cond, errno, strerror(errno)); } } while (0)

#define IOC_POLICY       _SIOW('P', 45, int)
#define IOC_HALT_OUT     _SIO('P', 34)
#define IOC_HALT_IN      _SIO('P', 33)
#define IOC_CUR_OPTR     _SIOR('P', 36, oss4_count_t)
#define IOC_GETERROR     _SIOR('P', 25, oss4_errinfo_t)
#define IOC_SYSINFO      _SIOR('X', 1, oss4_sysinfo_t)
#define IOC_NRMIX        _SIOR('X', 2, int)

static void test_passthrough(void)
{
	char buf[16];
	int fd = open("/dev/null", O_WRONLY);
	CHECK(fd >= 0);
	CHECK(write(fd, "x", 1) == 1);
	CHECK(close(fd) == 0);
	fd = open("/etc/hostname", O_RDONLY);
	if (fd >= 0) {
		CHECK(read(fd, buf, sizeof buf) >= 0);
		close(fd);
	}
	/* look-alikes must NOT be treated as OSS devices */
	errno = 0;
	CHECK(open("/dev/dsp_nonexistent", O_WRONLY) < 0 && errno == ENOENT);
	errno = 0;
	CHECK(open("/dev/dsp.bak", O_WRONLY) < 0 && errno == ENOENT);
}

static void test_playback(void)
{
	int fd = open("/dev/dsp", O_WRONLY), v, i;
	short *pcm;
	audio_buf_info bi;
	count_info ci;
	oss4_count_t oc;
	oss4_errinfo_t ei;
	oss4_sysinfo_t si;

	CHECK(fd >= 0);
	if (fd < 0) return;

	CHECK(ioctl(fd, OSS_GETVERSION, &v) == 0 && (v >> 16) >= 4);

	/* defaults of /dev/dsp: 8 bit mono 8 kHz */
	v = AFMT_QUERY; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_U8);

	v = AFMT_S16_LE; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_S16_LE);
	v = 2;           CHECK(ioctl(fd, SNDCTL_DSP_CHANNELS, &v) == 0 && v == 2);
	v = 44100;       CHECK(ioctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);
	v = 0;           CHECK(ioctl(fd, SNDCTL_DSP_SPEED, &v) == 0 && v == 44100);   /* query */
	v = 0;           CHECK(ioctl(fd, SOUND_PCM_READ_BITS, &v) == 0 && v == 16);

	/* OSS4 formats */
	v = AFMT_S32_LE; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_S32_LE);
	v = AFMT_FLOAT;  CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_FLOAT);
	v = AFMT_S24_LE; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_S24_LE);
	v = AFMT_S16_LE; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_S16_LE);
	/* unsupported format must not fail, it reports what is in effect */
	v = AFMT_VORBIS; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v != AFMT_VORBIS && v != 0);
	v = AFMT_S16_LE; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0 && v == AFMT_S16_LE);

	CHECK(ioctl(fd, SNDCTL_DSP_GETFMTS, &v) == 0);
	CHECK((v & AFMT_S16_LE) && (v & AFMT_S32_LE) && (v & AFMT_FLOAT));

	CHECK(ioctl(fd, SNDCTL_DSP_GETCAPS, &v) == 0 && (v & PCM_CAP_OUTPUT) && !(v & PCM_CAP_INPUT));

	CHECK(ioctl(fd, SNDCTL_DSP_GETBLKSIZE, &v) == 0 && v > 0 && (v & (v - 1)) == 0 /* pow2 */);
	CHECK(ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) == 0);
	CHECK(bi.fragsize > 0 && bi.fragstotal >= 2 && bi.bytes > 0 && bi.bytes <= bi.fragsize * bi.fragstotal);

	pcm = malloc(44100 * 4);
	for (i = 0; i < 44100 * 2; i++)
		pcm[i] = (short)(8000 * sin(i / 2 * 2 * M_PI * 440 / 44100.0));
	for (i = 0; i < 4; i++)
		CHECK(write(fd, pcm, 8192) == 8192);
	free(pcm);

	CHECK(ioctl(fd, SNDCTL_DSP_GETOPTR, &ci) == 0);
	CHECK(ioctl(fd, IOC_CUR_OPTR, &oc) == 0 && oc.samples >= 0);
	CHECK(ioctl(fd, IOC_GETERROR, &ei) == 0);
	CHECK(ioctl(fd, SNDCTL_DSP_GETODELAY, &v) == 0 && v >= 0);

	/* OSS4 policy changes the fragment size */
	{
		int small, large, p;
		p = 0;  CHECK(ioctl(fd, IOC_POLICY, &p) == 0);
		CHECK(ioctl(fd, SNDCTL_DSP_GETBLKSIZE, &small) == 0);
		p = 10; CHECK(ioctl(fd, IOC_POLICY, &p) == 0);
		CHECK(ioctl(fd, SNDCTL_DSP_GETBLKSIZE, &large) == 0);
		CHECK(small < large);
		p = 11; errno = 0; CHECK(ioctl(fd, IOC_POLICY, &p) < 0 && errno == EINVAL);
	}
	/* classic fragment API */
	v = (4 << 16) | 10;  CHECK(ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &v) == 0);
	CHECK(ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) == 0 && bi.fragsize >= 1024 && bi.fragstotal >= 2);

	/* OSS4 sysinfo works on any dsp fd */
	memset(&si, 0xaa, sizeof si);
	CHECK(ioctl(fd, IOC_SYSINFO, &si) == 0 && si.versionnum == OSS4_EMUL_VERSION);

	/* writes bounded by _IOC_SIZE: a 4-byte buffer must not be overrun */
	{
		struct { int v; int guard; } b = { 0, 0x5a5a5a5a };
		CHECK(ioctl(fd, IOC_NRMIX, &b) == 0 && b.guard == 0x5a5a5a5a);
	}

	CHECK(ioctl(fd, SNDCTL_DSP_SYNC, 0) == 0);
	CHECK(ioctl(fd, IOC_HALT_OUT, 0) == 0);
	CHECK(ioctl(fd, SNDCTL_DSP_RESET, 0) == 0);

	/* non-blocking via fcntl */
	CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) == 0);
	CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK);
	CHECK((fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY);

	/* poll / select readiness */
	{
		struct pollfd p = { .fd = fd, .events = POLLOUT };
		fd_set w;
		struct timeval tv = { 1, 0 };
		CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLOUT));
		FD_ZERO(&w); FD_SET(fd, &w);
		CHECK(select(fd + 1, NULL, &w, NULL, &tv) == 1 && FD_ISSET(fd, &w));
	}

	/* emulated descriptors cannot be duplicated */
	errno = 0; CHECK(dup(fd) < 0 && errno == ENOTSUP);

	CHECK(close(fd) == 0);
	errno = 0; CHECK(close(fd) < 0 && errno == EBADF);
}

static void test_enumeration(void)
{
	/* No hw cards in the test setup, but ALSA "default" works: it must show
	 * up as exactly one OSS4 audio device so SYSINFO-based enumeration works. */
	int fd = open("/dev/dsp", O_WRONLY), n = 0;
	oss4_sysinfo_t si;
	oss4_audioinfo_t ai;
	oss4_mixerinfo_t mi;

	CHECK(fd >= 0);
	if (fd < 0) return;
	CHECK(ioctl(fd, _SIOR('X', 1, oss4_sysinfo_t), &si) == 0);
	CHECK(si.numaudios >= 1 && si.nummixers >= 1 && si.numcards >= 1);
	for (n = 0; n < si.numaudios; n++) {
		memset(&ai, 0, sizeof ai);
		ai.dev = n;
		CHECK(ioctl(fd, _SIOWR('X', 7, oss4_audioinfo_t), &ai) == 0);
		CHECK(ai.dev == n && ai.name[0] && ai.enabled);
		/* single-direction engines, as on real OSS4 */
		CHECK(!!(ai.caps & PCM_CAP_OUTPUT) != !!(ai.caps & PCM_CAP_INPUT));
		CHECK(strncmp(ai.devnode, "dsp", 3) == 0);
	}
	memset(&ai, 0, sizeof ai);
	ai.dev = si.numaudios;                      /* one past the end */
	errno = 0;
	CHECK(ioctl(fd, _SIOWR('X', 7, oss4_audioinfo_t), &ai) < 0 && errno == ENOENT);
	memset(&mi, 0, sizeof mi);
	CHECK(ioctl(fd, _SIOWR('X', 10, oss4_mixerinfo_t), &mi) == 0 && mi.name[0]);
	close(fd);
}

/*
 * Replays what AeonWave's OSS4 backend (oss4.c) does, step by step:
 *  1. detect:  stat/access /dev/dsp0, SYSINFO on it, versionnum >= 0x040000
 *  2. names:   open /dev/mixer0, for i < numaudios: CARDINFO(card = i),
 *              devname = shortname + " " + longname
 *  3. ifaces:  AUDIOINFO_EX(i); skip !enabled / VIRTUAL; for playback skip
 *              engines with INPUT cap, for capture those with OUTPUT cap;
 *              engines whose name starts with devname give interface
 *              name + strlen(devname) + 1
 *  4. node:    nodenum = strtol(iface + 3) -> /dev/dsp<N>
 *  5. open and configure, GETPLAYVOL/RECVOL, GETOSPACE, AUDIOINFO_EX(N) on
 *     the fd, GETODELAY, ppoll(POLLOUT), write.
 */
static void test_aeonwave_flow(void)
{
	struct stat st;
	oss4_sysinfo_t si;
	int ctl, i, m, version;

	CHECK(stat("/dev/dsp0", &st) == 0 && S_ISCHR(st.st_mode));
	CHECK(access("/dev/dsp0", F_OK) == 0);
	{
		int fd = open("/dev/dsp0", O_WRONLY);
		CHECK(fd >= 0);
		if (fd < 0) return;
		CHECK(ioctl(fd, _SIOR('X', 1, oss4_sysinfo_t), &si) == 0);
		version = si.versionnum;
		CHECK(version >= 0x040000);
		close(fd);
	}

	ctl = open("/dev/mixer0", O_RDWR);
	CHECK(ctl >= 0);
	if (ctl < 0) return;
	CHECK(ioctl(ctl, _SIOR('X', 1, oss4_sysinfo_t), &si) == 0);

	for (m = 0; m < 2; m++) {                     /* 0 = capture, 1 = playback */
		int found = 0;
		for (i = 0; i < si.numaudios; i++) {
			oss4_card_info_t ci;
			oss4_audioinfo_t ai;
			char devname[256];
			int j;

			memset(&ci, 0, sizeof ci);
			ci.card = i;
			if (ioctl(ctl, _SIOWR('X', 11, oss4_card_info_t), &ci) < 0)
				continue;
			snprintf(devname, sizeof devname, "%s %s", ci.shortname, ci.longname);
			CHECK(ci.shortname[0] && ci.longname[0]);

			for (j = 0; j < si.numaudios; j++) {
				const char *iface;
				char path[32], *end;
				long node;
				int fd, v, delay;
				audio_buf_info bi;
				oss4_audioinfo_t chk;
				struct pollfd pfd;
				short buf[2048];

				memset(&ai, 0, sizeof ai);
				ai.dev = j;
				if (ioctl(ctl, _SIOWR('X', 13, oss4_audioinfo_t), &ai) < 0)
					continue;
				if (!ai.enabled || (ai.caps & PCM_CAP_VIRTUAL))
					continue;
				if (((ai.caps & PCM_CAP_OUTPUT) && !m) || ((ai.caps & PCM_CAP_INPUT) && m))
					continue;
				if (strncmp(ai.name, devname, strlen(devname)))
					continue;
				CHECK(strlen(ai.name) < sizeof ai.name);

				iface = ai.name + strlen(devname) + 1;
				CHECK(strncmp(iface, "pcm", 3) == 0);
				node = strtol(iface + 3, &end, 10);
				CHECK(*end == 0 && node == j);       /* pcmN <-> /dev/dspN <-> AUDIOINFO dev N */
				found++;

				snprintf(path, sizeof path, "/dev/dsp%ld", node);
				fd = open(path, m ? O_WRONLY : O_RDONLY);
				CHECK(fd >= 0);
				if (fd < 0) continue;
				v = 0;                CHECK(ioctl(fd, _SIOW('P', 30, int), &v) == 0);   /* COOKEDMODE */
				v = (1 << 16) | 10;   ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &v);
				v = AFMT_S16_LE;      CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0);
				v = 2;                CHECK(ioctl(fd, SNDCTL_DSP_CHANNELS, &v) == 0);
				v = 48000;            CHECK(ioctl(fd, SNDCTL_DSP_SPEED, &v) == 0);
				CHECK(ioctl(fd, SNDCTL_DSP_GETBLKSIZE, &v) == 0 && v > 0);
				v = -1;
				CHECK(ioctl(fd, m ? _SIOR('P', 24, int) : _SIOR('P', 41, int), &v) == 0);
				CHECK(v == 0x6464);                  /* else AeonWave would misread the volume */
				if (m) {
					CHECK(ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) == 0 && bi.fragsize > 0);
					v = 0x3232;
					CHECK(ioctl(fd, _SIOWR('P', 24, int), &v) == 0 && v == 0x3232);
					v = 101 | (101 << 8);
					errno = 0;
					CHECK(ioctl(fd, _SIOWR('P', 24, int), &v) < 0 && errno == EINVAL);
				}
				memset(&chk, 0, sizeof chk);
				chk.dev = (int)node;
				CHECK(ioctl(fd, _SIOWR('X', 13, oss4_audioinfo_t), &chk) == 0 && chk.enabled);
				CHECK(chk.min_channels >= 1 && chk.max_channels >= 2 && chk.max_rate >= 48000);
				if (m) {
					CHECK(ioctl(fd, SNDCTL_DSP_GETODELAY, &delay) == 0);
					pfd.fd = fd; pfd.events = POLLOUT | POLLERR | POLLNVAL;
					CHECK(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLOUT));
					memset(buf, 0, sizeof buf);
					CHECK(write(fd, buf, sizeof buf) == (ssize_t)sizeof buf);
				}
				/*
				 * AeonWave opens /dev/dsp0 for capture too.  If the same physical
				 * device has an engine in the other direction the open must work
				 * (with the right capabilities); if it has none (HDMI outputs,
				 * microphone-only devices) it must fail with EACCES.
				 */
				{
					int sibling = 0, k2, other, e, caps = 0;
					for (k2 = 0; k2 < si.numaudios; k2++) {
						oss4_audioinfo_t o;
						memset(&o, 0, sizeof o);
						o.dev = k2;
						if (ioctl(ctl, _SIOWR('X', 13, oss4_audioinfo_t), &o) < 0) continue;
						if (o.card_number == ai.card_number && o.port_number == ai.port_number &&
						    !!(o.caps & PCM_CAP_OUTPUT) != !!(ai.caps & PCM_CAP_OUTPUT))
							sibling = 1;
					}
					errno = 0;
					other = open(path, m ? O_RDONLY : O_WRONLY);
					e = errno;
					if (sibling) {
						CHECK(other >= 0);
						if (other >= 0) {
							CHECK(ioctl(other, SNDCTL_DSP_GETCAPS, &caps) == 0);
							CHECK(m ? (caps & PCM_CAP_INPUT) && !(caps & PCM_CAP_OUTPUT)
								: (caps & PCM_CAP_OUTPUT) && !(caps & PCM_CAP_INPUT));
						}
					} else
						CHECK(other < 0 && e == EACCES);
					if (other >= 0) close(other);
				}
				CHECK(close(fd) == 0);
			}
		}
		CHECK(found >= 1);                           /* otherwise AeonWave lists nothing */
	}
	close(ctl);
}

static void test_capture_and_duplex(void)
{
	char buf[4096];
	int fd = open("/dev/dsp", O_RDONLY), v;
	struct pollfd p;

	CHECK(fd >= 0);
	if (fd >= 0) {
		v = AFMT_S16_LE; CHECK(ioctl(fd, SNDCTL_DSP_SETFMT, &v) == 0);
		v = 1;           CHECK(ioctl(fd, SNDCTL_DSP_CHANNELS, &v) == 0);
		v = 48000;       CHECK(ioctl(fd, SNDCTL_DSP_SPEED, &v) == 0);
		CHECK(read(fd, buf, sizeof buf) > 0);
		CHECK(ioctl(fd, SNDCTL_DSP_GETCAPS, &v) == 0 && (v & PCM_CAP_INPUT) && !(v & PCM_CAP_OUTPUT));
		CHECK(ioctl(fd, IOC_HALT_IN, 0) == 0);
		p.fd = fd; p.events = POLLIN;
		{
			int rc = poll(&p, 1, 1000);
			CHECK(rc == 1 && (p.revents & POLLIN));
			if (!(rc == 1 && (p.revents & POLLIN)))
				fprintf(stderr, "  (poll returned %d, revents=0x%x)\n", rc, p.revents);
		}
		errno = 0; CHECK(write(fd, buf, 16) < 0 && errno == EBADF);
		CHECK(close(fd) == 0);
	}
	fd = open("/dev/dsp", O_RDWR);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(ioctl(fd, SNDCTL_DSP_GETCAPS, &v) == 0 && (v & DSP_CAP_DUPLEX));
		memset(buf, 0, sizeof buf);
		CHECK(write(fd, buf, sizeof buf) > 0);
		CHECK(read(fd, buf, sizeof buf) > 0);
		CHECK(close(fd) == 0);
	}
}

static void test_mmap(void)
{
	int fd = open("/dev/dsp", O_WRONLY), v, frag = 0x0004000b;
	audio_buf_info bi;
	count_info ci;
	void *m;
	size_t len;

	CHECK(fd >= 0);
	if (fd < 0) return;
	v = AFMT_S16_LE; ioctl(fd, SNDCTL_DSP_SETFMT, &v);
	v = 2;           ioctl(fd, SNDCTL_DSP_CHANNELS, &v);
	v = 44100;       ioctl(fd, SNDCTL_DSP_SPEED, &v);
	ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &frag);
	CHECK(ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) == 0);
	len = (size_t)bi.fragsize * bi.fragstotal;
	v = 0; CHECK(ioctl(fd, SNDCTL_DSP_SETTRIGGER, &v) == 0);
	m = mmap(NULL, len, PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(m != MAP_FAILED);
	if (m != MAP_FAILED) {
		memset(m, 0, len);
		v = PCM_ENABLE_OUTPUT; CHECK(ioctl(fd, SNDCTL_DSP_SETTRIGGER, &v) == 0);
		usleep(20000);
		CHECK(ioctl(fd, SNDCTL_DSP_GETOPTR, &ci) == 0 && ci.ptr >= 0 && (size_t)ci.ptr < len);
		CHECK(munmap(m, len) == 0);
	}
	CHECK(close(fd) == 0);
}

static void test_stdio_and_misc(void)
{
	FILE *f = fopen("/dev/dsp", "w");
	char z[1024] = { 0 };
	CHECK(f != NULL);
	if (f) {
		CHECK(fwrite(z, 1, sizeof z, f) == sizeof z);
		CHECK(fclose(f) == 0);
	}
	/* no mixer hardware in the test setup: must fail cleanly, not crash */
	errno = 0;
	{
		int fd = open("/dev/mixer", O_RDWR);
		if (fd >= 0)
			close(fd);
		else
			CHECK(errno != 0);
	}
}

int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	hermetic_setup();
	test_passthrough();
	test_playback();
	test_enumeration();
	test_aeonwave_flow();
	test_capture_and_duplex();
	test_mmap();
	test_stdio_and_misc();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
