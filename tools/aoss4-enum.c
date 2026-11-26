/*
 * aoss4-enum - enumerate OSS4 devices the way a real OSS4 application does.
 *
 * Uses only the plain OSS API (open/ioctl/stat/access), nothing from aoss4,
 * so it can tell whether the emulation, or the application you are testing,
 * is at fault.  Run it as:   aoss4 aoss4-enum [-v]
 *
 * Exit status: 0 = at least one audio device found, 1 = none, 2 = emulation
 * not active (no OSS device nodes visible at all).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "oss4-compat.h"

#define IOC_SYSINFO   _SIOR('X', 1, oss4_sysinfo_t)
#define IOC_AUDIOINFO _SIOWR('X', 7, oss4_audioinfo_t)
#define IOC_MIXERINFO _SIOWR('X', 10, oss4_mixerinfo_t)
#define IOC_CARDINFO  _SIOWR('X', 11, oss4_card_info_t)

static int verbose;

static int preload_active(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char line[1024];
	int found = 0;
	if (!f) return -1;
	while (fgets(line, sizeof line, f))
		if (strstr(line, "libaoss4")) { found = 1; break; }
	fclose(f);
	return found;
}

static void probe_node(const char *path, int oflag)
{
	struct stat st;
	int acc = access(path, F_OK), saved, fd;
	printf("  %-16s access:%-3s ", path, acc == 0 ? "yes" : "NO");
	if (stat(path, &st) == 0)
		printf("stat:%s %u:%u  ", S_ISCHR(st.st_mode) ? "chr" : S_ISDIR(st.st_mode) ? "dir" : "other",
		       major(st.st_rdev), minor(st.st_rdev));
	else
		printf("stat:FAIL(%s)  ", strerror(errno));
	errno = 0;
	fd = open(path, oflag | O_NONBLOCK);
	saved = errno;
	if (fd >= 0) { printf("open:ok\n"); close(fd); }
	else printf("open:FAIL(%s)\n", strerror(saved));
}

static const char *fmt_str(int f, char *buf, size_t n)
{
	static const struct { int bit; const char *name; } t[] = {
		{ AFMT_U8, "U8" }, { AFMT_S8, "S8" }, { AFMT_S16_LE, "S16LE" }, { AFMT_S16_BE, "S16BE" },
		{ AFMT_S24_LE, "S24LE" }, { AFMT_S24_PACKED, "S24P" }, { AFMT_S32_LE, "S32LE" },
		{ AFMT_FLOAT, "FLOAT" }, { AFMT_MU_LAW, "ULAW" }, { AFMT_A_LAW, "ALAW" },
	};
	size_t i, len = 0;
	buf[0] = 0;
	for (i = 0; i < sizeof t / sizeof t[0]; i++)
		if (f & t[i].bit)
			len += snprintf(buf + len, n - len, "%s%s", len ? "," : "", t[i].name);
	return buf;
}

int main(int argc, char **argv)
{
	oss4_sysinfo_t si;
	int ctl = -1, i, pre, nodes_ok = 0, audio_ok = 0;
	const char *ctl_path = "/dev/mixer";
	char fb[160];

	if (argc > 1 && !strcmp(argv[1], "-v")) verbose = 1;
	if (argc > 1 && !strcmp(argv[1], "-h")) {
		printf("usage: aoss4-enum [-v]\n(run under aoss4 to test the emulation)\n");
		return 0;
	}

	pre = preload_active();
	printf("== environment\n  aoss4 preloaded in this process: %s\n",
	       pre == 1 ? "yes" : pre == 0 ? "NO (run as: aoss4 aoss4-enum)" : "unknown");
	printf("  LD_PRELOAD=%s\n  ALSA_CONFIG_PATH=%s\n", getenv("LD_PRELOAD") ? getenv("LD_PRELOAD") : "(unset)",
	       getenv("ALSA_CONFIG_PATH") ? getenv("ALSA_CONFIG_PATH") : "(unset)");

	printf("== device node probes (what an application sees before it opens)\n");
	probe_node("/dev/dsp", O_WRONLY);
	probe_node("/dev/dsp0", O_WRONLY);
	probe_node("/dev/dspW", O_WRONLY);
	probe_node("/dev/mixer", O_RDWR);
	probe_node("/dev/midi00", O_RDONLY);
	probe_node("/dev/sndstat", O_RDONLY);
	{
		struct stat st;
		if (access("/dev/dsp", F_OK) == 0 && stat("/dev/dsp", &st) == 0) nodes_ok = 1;
	}

	printf("== SNDCTL_SYSINFO\n");
	ctl = open(ctl_path, O_RDWR);
	if (ctl < 0) {
		printf("  open(%s) failed: %s; trying /dev/dsp\n", ctl_path, strerror(errno));
		ctl_path = "/dev/dsp";
		ctl = open(ctl_path, O_WRONLY | O_NONBLOCK);
	}
	if (ctl < 0) {
		printf("  open(%s) failed: %s\n", ctl_path, strerror(errno));
		printf("\nRESULT: no OSS device could be opened%s\n",
		       pre == 0 ? " - aoss4 is not active in this process" : "");
		return nodes_ok || pre == 1 ? 1 : 2;
	}
	memset(&si, 0, sizeof si);
	if (ioctl(ctl, IOC_SYSINFO, &si) < 0) {
		printf("  SNDCTL_SYSINFO via %s failed: %s\n", ctl_path, strerror(errno));
		return 1;
	}
	printf("  via %s: product '%s' version '%s' (0x%06x) license '%s'\n", ctl_path, si.product,
	       si.version, si.versionnum, si.license);
	printf("  numaudios=%d numaudioengines=%d nummixers=%d numcards=%d nummidis=%d\n",
	       si.numaudios, si.numaudioengines, si.nummixers, si.numcards, si.nummidis);

	printf("== audio devices (SNDCTL_AUDIOINFO)\n");
	for (i = 0; i < si.numaudios; i++) {
		oss4_audioinfo_t ai;
		char path[48];
		int fd;
		memset(&ai, 0, sizeof ai);
		ai.dev = i;
		if (ioctl(ctl, IOC_AUDIOINFO, &ai) < 0) {
			printf("  [%d] AUDIOINFO failed: %s\n", i, strerror(errno));
			continue;
		}
		printf("  [%d] %s\n", i, ai.name);
		printf("      devnode=/dev/%s card=%d port=%d caps=0x%x%s%s%s enabled=%d\n", ai.devnode,
		       ai.card_number, ai.port_number, ai.caps,
		       ai.caps & PCM_CAP_OUTPUT ? " OUT" : "", ai.caps & PCM_CAP_INPUT ? " IN" : "",
		       ai.caps & DSP_CAP_DUPLEX ? " DUPLEX" : "", ai.enabled);
		if (verbose) {
			printf("      rate %d-%d ch %d-%d handle=%s\n", ai.min_rate, ai.max_rate,
			       ai.min_channels, ai.max_channels, ai.handle);
			printf("      oformats: %s\n", fmt_str(ai.oformats, fb, sizeof fb));
			printf("      iformats: %s\n", fmt_str(ai.iformats, fb, sizeof fb));
		}
		/* the way AeonWave maps it: "<CARDINFO short> <long> <interface>" */
		{
			int c;
			for (c = 0; c < si.numcards; c++) {
				oss4_card_info_t ci;
				char devname[256];
				memset(&ci, 0, sizeof ci);
				ci.card = c;
				if (ioctl(ctl, IOC_CARDINFO, &ci) < 0)
					continue;
				snprintf(devname, sizeof devname, "%s %s", ci.shortname, ci.longname);
				if (!strncmp(ai.name, devname, strlen(devname))) {
					printf("      card %d '%s' -> interface '%s' -> /dev/dsp%ld\n", c, devname,
					       ai.name + strlen(devname) + 1,
					       strtol(ai.name + strlen(devname) + 1 + 3, NULL, 10));
					break;
				}
			}
			if (c == si.numcards)
				printf("      WARNING: name does not start with any CARDINFO name; "
				       "applications that match engines to cards will not list it\n");
		}
		snprintf(path, sizeof path, "/dev/%s", ai.devnode);
		fd = open(path, (ai.caps & PCM_CAP_OUTPUT ? O_WRONLY : O_RDONLY) | O_NONBLOCK);
		if (fd >= 0) {
			int v = AFMT_S16_LE, ch = 2, rate = 48000;
			ioctl(fd, SNDCTL_DSP_SETFMT, &v);
			ioctl(fd, SNDCTL_DSP_CHANNELS, &ch);
			ioctl(fd, SNDCTL_DSP_SPEED, &rate);
			printf("      open(%s): ok, negotiated %d ch @ %d Hz\n", path, ch, rate);
			audio_ok++;
			close(fd);
		} else
			printf("      open(%s): FAIL (%s)\n", path, strerror(errno));
	}

	printf("== mixers (SNDCTL_MIXERINFO) and cards (SNDCTL_CARDINFO)\n");
	for (i = 0; i < si.nummixers; i++) {
		oss4_mixerinfo_t mi;
		memset(&mi, 0, sizeof mi);
		mi.dev = i;
		if (ioctl(ctl, IOC_MIXERINFO, &mi) < 0)
			printf("  mixer %d: FAIL (%s)\n", i, strerror(errno));
		else
			printf("  mixer %d: '%s' id=%s card=%d\n", i, mi.name, mi.id, mi.card_number);
	}
	for (i = 0; i < si.numcards; i++) {
		oss4_card_info_t ci;
		memset(&ci, 0, sizeof ci);
		ci.card = i;
		if (ioctl(ctl, IOC_CARDINFO, &ci) < 0)
			printf("  card %d: FAIL (%s)\n", i, strerror(errno));
		else
			printf("  card %d: '%s' / '%s'\n", i, ci.shortname, ci.longname);
	}
	close(ctl);

	{
		FILE *f = fopen("/dev/sndstat", "r");
		char line[256];
		int n = 0;
		printf("== /dev/sndstat\n");
		if (!f) printf("  cannot open: %s\n", strerror(errno));
		else {
			while (fgets(line, sizeof line, f) && (verbose || n < 12)) { printf("  | %s", line); n++; }
			fclose(f);
		}
	}

	printf("\nRESULT: %d audio device(s) reported, %d opened successfully\n", si.numaudios, audio_ok);
	if (si.numaudios == 0)
		printf("HINT: run with ALSA_OSS_DEBUG=1 to see why enumeration found nothing.\n");
	return si.numaudios > 0 ? 0 : 1;
}
