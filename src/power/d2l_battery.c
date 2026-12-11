/*
 * d2l_battery: keep the battery level in HarmonyOS current (hmos2dream2lte).
 *
 * The MAX17050 fuel gauge on the S8/S8+ has no interrupt in the mainline device tree, so the kernel only announces
 * a power_supply change when the charger changes it (plug in or out). HarmonyOS's battery service reads the gauge
 * on those announcements only, and the status bar percentage stood still on battery. This daemon (root, init service
 * d2l_battery) reads capacity and status every 20 s and, when either changed, writes "change" to the battery's
 * uevent file: the kernel then sends the same uevent as on a charger change.
 *   d2l_battery [seconds] [power_supply name]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int read_str(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, len - 1);

	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	return 0;
}

int main(int argc, char **argv)
{
	int period = argc > 1 ? atoi(argv[1]) : 20;
	const char *name = argc > 2 ? argv[2] : "battery";
	char cap_path[128], status_path[128], uevent_path[128];
	char last[64] = "";

	if (period < 5)
		period = 5;
	snprintf(cap_path, sizeof(cap_path), "/sys/class/power_supply/%s/capacity", name);
	snprintf(status_path, sizeof(status_path), "/sys/class/power_supply/%s/status", name);
	snprintf(uevent_path, sizeof(uevent_path), "/sys/class/power_supply/%s/uevent", name);
	for (;;) {
		char cap[16] = "", status[32] = "", now[64];

		if (read_str(cap_path, cap, sizeof(cap)) == 0) {
			read_str(status_path, status, sizeof(status));
			snprintf(now, sizeof(now), "%s/%s", cap, status);
			if (strcmp(now, last)) {
				int fd = open(uevent_path, O_WRONLY | O_CLOEXEC);

				if (fd >= 0) {
					(void)!write(fd, "change", 6);
					close(fd);
				}
				strcpy(last, now);
			}
		}
		sleep(period);
	}
}
