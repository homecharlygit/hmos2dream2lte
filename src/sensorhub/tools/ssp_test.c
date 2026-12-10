/*
 * ssp_test: talk Samsung's SSP sensor-hub protocol to the BCM4774 through /dev/bbd_shmd (bcm4774.ko) while lhd
 * runs, and print sensor data. Bring-up tool for hmos2dream2lte.
 *
 * AP -> hub: a 9-byte header {u8 cmd; u16 length; u16 options; u32 data}. For AP2HUB_WRITE with a payload the hub
 * answers with an AP2HUB_WRITE frame carrying the same options, and the AP then writes the payload. For
 * AP2HUB_READ the hub answers with an AP2HUB_READ frame and `length` bytes of data.
 * hub -> AP: frames {u16 options; u16 length} followed, for AP2HUB_READ and HUB2AP_WRITE, by `length` bytes.
 * HUB2AP_WRITE data is a list of messages; sensor data is MSG2AP_INST_BYPASS_DATA (0x37), sensor type, values,
 * u64 timestamp.
 *
 * usage: ssp_test [sensor type (0: accelerometer)] [delay ms] [seconds]
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { AP2HUB_READ = 0, AP2HUB_WRITE, HUB2AP_WRITE, AP2HUB_READY };

#define MSG2SSP_AP_WHOAMI		0x0f
#define MSG2SSP_AP_FIRMWARE_REV		0xf0
#define MSG2SSP_AP_SENSOR_FORMATION	0xf1
#define MSG2SSP_AP_SENSOR_SCANNING	0xf4
#define MSG2SSP_INST_BYPASS_SENSOR_ADD	0xa1
#define MSG2SSP_INST_BYPASS_SENSOR_REMOVE 0xa2
#define MSG2AP_INST_BYPASS_DATA		0x37
#define MSG2AP_INST_SENSOR_INIT_DONE	0x0a
#define MSG2AP_INST_DEBUG_DATA		0x03
#define MSG2AP_INST_TIMESTAMP_OFFSET	0xa8
#define DEVICE_ID			0x55

static int fd;
static unsigned char rx[65536];
static size_t rx_len;
static int samples;

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void hexdump(const char *what, const unsigned char *p, size_t n)
{
	printf("%s (%zu):", what, n);
	for (size_t i = 0; i < n && i < 48; i++)
		printf(" %02x", p[i]);
	printf(n > 48 ? " ...\n" : "\n");
}

static int16_t s16(const unsigned char *p) { return (int16_t)(p[0] | p[1] << 8); }

/* value bytes per sensor type in a 0x37 message (sensor_list.h, this firmware) */
static int value_size(int type)
{
	switch (type) {
	case 0: return 6;	/* accelerometer: x, y, z (s16) */
	case 1: return 12;	/* gyroscope: x, y, z (s32) */
	case 4: return 8;	/* magnetic */
	case 5: return 6;	/* pressure */
	case 7: return 3;	/* proximity */
	case 9: return 18;	/* light (lux build) */
	default: return -1;
	}
}

static void hub_data(const unsigned char *p, size_t n)
{
	size_t i = 0;

	while (i < n) {
		unsigned char inst = p[i++];

		if (inst == MSG2AP_INST_BYPASS_DATA && i < n) {
			int type = p[i++], sz = value_size(type);

			if (sz < 0 || i + sz + 8 > n) {
				hexdump("  sensor data, unknown layout", p + i - 2, n - i + 2);
				return;
			}
			if (type == 0)
				printf("  accel  x %6d  y %6d  z %6d", s16(p + i), s16(p + i + 2), s16(p + i + 4));
			else if (type == 7)
				printf("  proximity %s (raw %u)\n", p[i] ? "near" : "far", p[i + 1] | p[i + 2] << 8);
			else
				hexdump("  sensor values", p + i, sz);
			i += sz;
			uint64_t ts = 0;
			memcpy(&ts, p + i, 8);
			i += 8;
			if (type == 0)
				printf("  t %llu\n", (unsigned long long)ts);
			samples++;
		} else if (inst == MSG2AP_INST_DEBUG_DATA && i + 2 <= n) {
			size_t len = p[i] | p[i + 1] << 8;

			i += 2;
			if (i + len > n)
				len = n - i;
			printf("  hub log: %.*s\n", (int)strcspn((const char *)p + i, "\n\0") < (int)len ?
			       (int)strcspn((const char *)p + i, "\0") : (int)len, p + i);
			i += len;
		} else if (inst == MSG2AP_INST_SENSOR_INIT_DONE) {
			printf("  hub: sensor init done\n");
		} else {
			hexdump("  hub message", p + i - 1, n - i + 1);
			return;
		}
	}
}

/* read what the hub sent within `ms`; return the first frame of type `want` with options `opt` */
static int wait_frame(int want, uint16_t opt, unsigned char *out, size_t out_len, int ms)
{
	double end = now() + ms / 1000.0;

	for (;;) {
		/* parse complete frames */
		while (rx_len >= 4) {
			uint16_t o = rx[0] | rx[1] << 8, len = rx[2] | rx[3] << 8;
			int type = o & 3;
			size_t total = 4 + ((type == AP2HUB_READ || type == HUB2AP_WRITE) ? len : 0);

			if (rx_len < total)
				break;
			int match = type == want && o == opt;

			if (type == HUB2AP_WRITE)
				hub_data(rx + 4, len);
			else if (match && out)
				memcpy(out, rx + 4, len < out_len ? len : out_len);
			else if (!match)
				printf("  frame type %d options 0x%04x length %u\n", type, o, len);
			memmove(rx, rx + total, rx_len - total);
			rx_len -= total;
			if (match)
				return 0;
		}
		int left = (int)((end - now()) * 1000);

		if (left <= 0)
			return want < 0 ? 0 : -ETIMEDOUT;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };

		if (poll(&pfd, 1, left) <= 0)
			continue;
		ssize_t r = read(fd, rx + rx_len, sizeof(rx) - rx_len);

		if (r < 0 && errno != EAGAIN)
			return -errno;
		if (r > 0)
			rx_len += r;
	}
}

static int send_header(uint8_t cmd, uint16_t length, uint16_t options, uint32_t data)
{
	unsigned char h[9] = { cmd, length, length >> 8, options, options >> 8, data, data >> 8, data >> 16,
			       data >> 24 };

	for (int tries = 0; tries < 50; tries++) {
		if (write(fd, h, sizeof(h)) == sizeof(h))
			return 0;
		if (errno != EAGAIN)
			break;
		usleep(100000);		/* lhd has not opened /dev/bbd_sensor yet */
	}
	return -errno;
}

static int hub_read(uint8_t cmd, unsigned char *buf, uint16_t len)
{
	int ret = send_header(cmd, len, AP2HUB_READ, 0);

	return ret ? ret : wait_frame(AP2HUB_READ, AP2HUB_READ, buf, len, 1000);
}

static int hub_write(uint8_t cmd, const unsigned char *payload, uint16_t len)
{
	int ret = send_header(cmd, len, AP2HUB_WRITE, 0);

	if (ret || !len)
		return ret;
	ret = wait_frame(AP2HUB_WRITE, AP2HUB_WRITE, NULL, 0, 1000);
	if (ret)
		return ret;
	return write(fd, payload, len) == len ? 0 : -errno;
}

int main(int argc, char **argv)
{
	int type = argc > 1 ? atoi(argv[1]) : 0;
	int32_t delay = argc > 2 ? atoi(argv[2]) : 100;
	int secs = argc > 3 ? atoi(argv[3]) : 5;
	unsigned char b[16];
	int ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	fd = open("/dev/bbd_shmd", O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror("/dev/bbd_shmd");
		return 1;
	}
	wait_frame(-1, 0, NULL, 0, 200);	/* drain anything pending */

	memset(b, 0, sizeof(b));
	ret = hub_read(MSG2SSP_AP_WHOAMI, b, 1);
	printf("whoami: %s 0x%02x (expect 0x%02x)\n", ret ? strerror(-ret) : "ok", b[0], DEVICE_ID);
	if (ret)
		return 2;

	memset(b, 0, sizeof(b));
	ret = hub_read(MSG2SSP_AP_FIRMWARE_REV, b, 4);
	printf("firmware rev: %s %u\n", ret ? strerror(-ret) : "ok", b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24);

	memset(b, 0, sizeof(b));
	ret = hub_read(MSG2SSP_AP_SENSOR_SCANNING, b, 8);
	uint64_t scan = 0;

	memcpy(&scan, b, 8);
	printf("sensors present: %s 0x%016llx\n", ret ? strerror(-ret) : "ok", (unsigned long long)scan);

	/* mounting: accelerometer/gyroscope and magnetometer positions from the rev 10 vendor DT */
	unsigned char pos[3] = { 5, 5, 6 };

	ret = hub_write(MSG2SSP_AP_SENSOR_FORMATION, pos, 3);
	printf("sensor formation: %s\n", ret ? strerror(-ret) : "ok");

	unsigned char add[10] = { (unsigned char)type };

	memcpy(add + 1, &delay, 4);		/* sampling period, ms; batch latency 0; flags 0 */
	ret = hub_write(MSG2SSP_INST_BYPASS_SENSOR_ADD, add, sizeof(add));
	printf("add sensor %d every %d ms: %s\n", type, delay, ret ? strerror(-ret) : "ok");

	wait_frame(-1, 0, NULL, 0, secs * 1000);
	printf("%d samples in %d s\n", samples, secs);

	unsigned char rm[5] = { (unsigned char)type };

	memcpy(rm + 1, &delay, 4);
	ret = hub_write(MSG2SSP_INST_BYPASS_SENSOR_REMOVE, rm, sizeof(rm));
	printf("remove sensor: %s\n", ret ? strerror(-ret) : "ok");
	close(fd);
	return samples ? 0 : 3;
}
