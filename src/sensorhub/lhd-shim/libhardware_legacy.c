/* libhardware_legacy stand-in for lhd on HarmonyOS: wake locks straight through the kernel's
   /sys/power/wake_lock, no binder suspend service (which waits forever for Android properties) */
extern int open(const char *, int, ...);
extern long write(int, const void *, unsigned long);
extern int close(int);
extern unsigned long strlen(const char *);
static int put(const char *path, const char *id)
{
	int fd = open(path, 01 /* O_WRONLY */ | 02000000 /* O_CLOEXEC */);
	if (fd < 0)
		return 0;	/* no wakelock support or no permission: not fatal for lhd */
	write(fd, id, strlen(id));
	close(fd);
	return 0;
}
int acquire_wake_lock(int lock, const char *id) { (void)lock; return put("/sys/power/wake_lock", id); }
int release_wake_lock(const char *id) { return put("/sys/power/wake_unlock", id); }
