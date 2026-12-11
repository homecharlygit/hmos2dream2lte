/*
 * d2l_touchboost: raise the minimum CPU and GPU clocks while the touchscreen is in use (hmos2dream2lte).
 *
 * HarmonyOS hands its touch, scroll and app-start boosts to Huawei's perfgenius service, which only knows the Kirin
 * and does nothing on the Exynos 8895. Without a boost, schedutil and the panfrost devfreq governor start every
 * swipe at the lowest clocks and catch up a few frames late. This daemon (root, init service d2l_touchboost) reads
 * the touchscreen's input events and, from the first event until 1.5 s after the last one, sets:
 *   little cluster (policy0) min 1248 MHz, big cluster (policy4) min 1469 MHz, GPU (panfrost devfreq) min 546 MHz (its top step:
 *   app open/close animations are GPU-bound, and simple_ondemand leaves the GPU at 260 MHz during them).
 * Writes only happen when the boost starts or ends. A minimum above the current maximum (thermal limit) is lowered
 * to that maximum. Settings: d2l_touchboost [hold ms] [little kHz] [big kHz] [gpu Hz] (0 = leave alone).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAX_DEVS 8
#define BITS_LONG (8 * sizeof(long))
#define TEST_BIT(b, a) (((a)[(b) / BITS_LONG] >> ((b) % BITS_LONG)) & 1)

struct knob {
	const char *min;	/* minimum frequency file */
	const char *max;	/* its maximum (to clamp to) */
	long boost;
	long saved;
};

static struct knob knobs[] = {
	{ "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq",
	  "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", 1248000, -1 },
	{ "/sys/devices/system/cpu/cpufreq/policy4/scaling_min_freq",
	  "/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq", 1469000, -1 },
	{ "/sys/class/devfreq/13900000.gpu/min_freq", "/sys/class/devfreq/13900000.gpu/max_freq", 546000000, -1 },
};
#define NKNOBS (sizeof(knobs) / sizeof(knobs[0]))

static void klog(const char *fmt, ...)
{
	char buf[256];
	int n = snprintf(buf, sizeof(buf), "<6>d2l-touchboost: ");
	va_list ap;

	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 2)
		n = sizeof(buf) - 2;
	buf[n++] = '\n';
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

	if (fd >= 0) {
		(void)!write(fd, buf, n);
		close(fd);
	}
}

static long read_long(const char *path)
{
	char b[32] = "";
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	ssize_t r = read(fd, b, sizeof(b) - 1);

	close(fd);
	return r > 0 ? atol(b) : -1;
}

static int write_long(const char *path, long v)
{
	char b[32];
	int n = snprintf(b, sizeof(b), "%ld", v);
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	int ret = write(fd, b, n) == n ? 0 : -errno;

	close(fd);
	return ret;
}

static void boost(int on)
{
	for (unsigned i = 0; i < NKNOBS; i++) {
		struct knob *k = &knobs[i];

		if (k->boost <= 0)
			continue;
		if (on) {
			k->saved = read_long(k->min);
			long max = read_long(k->max), v = k->boost;

			if (max > 0 && v > max)
				v = max;
			if (k->saved >= 0 && v > k->saved)
				write_long(k->min, v);
		} else if (k->saved >= 0) {
			write_long(k->min, k->saved);
			k->saved = -1;
		}
	}
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* touchscreens: absolute multitouch position */
static int open_touchscreens(struct pollfd *pfd)
{
	int n = 0;
	DIR *d = opendir("/dev/input");
	struct dirent *e;

	if (!d)
		return 0;
	while ((e = readdir(d)) && n < MAX_DEVS) {
		char path[64];
		unsigned long abs[(ABS_MAX + BITS_LONG) / BITS_LONG] = { 0 };
		char name[64] = "";

		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

		if (fd < 0)
			continue;
		if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) < 0 || !TEST_BIT(ABS_MT_POSITION_X, abs)) {
			close(fd);
			continue;
		}
		ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
		klog("watching %s (%s)", path, name);
		pfd[n].fd = fd;
		pfd[n].events = POLLIN;
		n++;
	}
	closedir(d);
	return n;
}

int main(int argc, char **argv)
{
	int hold = argc > 1 ? atoi(argv[1]) : 1500;
	struct pollfd pfd[MAX_DEVS];
	int n = 0;

	for (unsigned i = 0; i < NKNOBS && (int)i + 2 < argc; i++)
		knobs[i].boost = atol(argv[i + 2]);
	/* the touchscreen driver may still be probing at boot */
	for (int tries = 0; tries < 60 && !(n = open_touchscreens(pfd)); tries++)
		sleep(1);
	if (!n) {
		klog("no touchscreen found");
		return 1;
	}
	klog("boost for %d ms after touch: little %ld kHz, big %ld kHz, gpu %ld Hz", hold, knobs[0].boost,
	     knobs[1].boost, knobs[2].boost);
	int boosted = 0;
	long long until = 0;

	for (;;) {
		int timeout = -1;

		if (boosted) {
			long long left = until - now_ms();

			if (left <= 0) {
				boost(0);
				boosted = 0;
				continue;
			}
			timeout = (int)left;
		}
		int r = poll(pfd, n, timeout);

		if (r < 0 && errno != EINTR)
			return 1;
		if (r <= 0)
			continue;
		for (int i = 0; i < n; i++) {
			struct input_event ev[64];

			if (!(pfd[i].revents & POLLIN))
				continue;
			while (read(pfd[i].fd, ev, sizeof(ev)) > 0)
				;
		}
		if (!boosted) {
			boost(1);
			boosted = 1;
		}
		until = now_ms() + hold;
	}
}
