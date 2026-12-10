// SPDX-License-Identifier: GPL-2.0
/*
 * aod_emu: /dev/aod for HarmonyOS's aod_service on the Galaxy S8+ (dream2lte).
 *
 * On Huawei phones /dev/aod belongs to the sensorhub driver: aod_service hands it the always-on screen (clock
 * bitmaps, positions, time) and the sensorhub redraws the clock every minute while the application processor
 * sleeps. This phone has no such co-processor, so:
 *
 *  - aod_service allocates the screen's bitmaps from /dev/dma_heap/aod_heap (aod_heap.c: ordinary pages);
 *  - this file takes the layout, time zone and bitmaps from its ioctls and, while the AOD is up (AodStart/AodResume
 *    until AodPause), wakes the phone at every minute boundary with an RTC alarm;
 *  - the display composer, which owns the panel, waits on /dev/aod_display (aod_display.h), redraws the clock
 *    digits over the frame HarmonyOS left on the panel and lets the phone sleep again.
 *
 * ioctl numbers (from libaod_service.z.so, all _IO*(0xb2, nr, 8 bytes): the argument points to a struct that starts
 * with its own size in bytes):
 *   W 0x01 AodStart          W 0x04 AodResume          R 0x05 AodBeginUpdate    W 0x06 AodEndUpdate
 *   W 0x07 SetTimeInfo       W 0x08 SetTimeDataSize    W 0x09 SetTimeRect       W 0x15 SetGeneralCommonInfo /
 *                                                                                    AodUpdateTimeRect
 *   W 0x16 SetDynamicFB      W 0x17 ReleaseIonBitmap   W 0x18 SetFoldInfo       R 0x19 AodPause
 *   W 0x1a GetPos            W 0x1d GetAodBackLight    W 0x1e SetDisplayParam   W 0x20 SetVivobusLevel
 *   W 0x21 GetAodShowStatus  W 0x22 SetRenderBuffer
 */
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/mutex.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/alarmtimer.h>
#include <linux/pm_wakeup.h>
#include <linux/workqueue.h>
#include <linux/timekeeping.h>

#include "aod.h"
#include "aod_display.h"

#define AOD_MAGIC 0xb2
#define PAYLOAD_MAX 1024

static bool trace = true;
module_param(trace, bool, 0644);
MODULE_PARM_DESC(trace, "log every aod_service ioctl with its payload");

static unsigned int dump_max = 256;
module_param(dump_max, uint, 0644);
MODULE_PARM_DESC(dump_max, "bytes of each ioctl payload to log");

static bool dump_fbs;
module_param(dump_fbs, bool, 0444);
MODULE_PARM_DESC(dump_fbs, "debug: readable bitmaps in /sys/kernel/aod_emu/fbN (shows notification content!)");

static const char *aod_name(unsigned int nr)
{
	switch (nr) {
	case 0x01: return "AodStart";
	case 0x04: return "AodResume";
	case 0x05: return "AodBeginUpdate";
	case 0x06: return "AodEndUpdate";
	case 0x07: return "SetTimeInfo";
	case 0x08: return "SetTimeDataSize";
	case 0x09: return "SetTimeRect";
	case 0x15: return "SetGeneralCommonInfo/UpdateTimeRect";
	case 0x16: return "SetDynamicFB";
	case 0x17: return "ReleaseIonBitmapBuffer";
	case 0x18: return "SetFoldInfo";
	case 0x19: return "AodPause";
	case 0x1a: return "GetPos";
	case 0x1d: return "GetAodBackLight";
	case 0x1e: return "SetDisplayParam";
	case 0x20: return "SetVivobusLevel";
	case 0x21: return "GetAodShowStatus";
	case 0x22: return "SetRenderBuffer";
	default: return "?";
	}
}

/* copy as much of [uptr, uptr + len) as is readable; returns the number of bytes copied */
static size_t copy_some(void *dst, const void __user *uptr, size_t len)
{
	size_t done = 0;

	while (done < len) {
		size_t chunk = min_t(size_t, len - done, PAGE_SIZE - (((unsigned long)uptr + done) & (PAGE_SIZE - 1)));

		if (copy_from_user(dst + done, uptr + done, chunk))
			break;
		done += chunk;
	}
	return done;
}

static u32 rd32(const u8 *p, size_t n, size_t off)
{
	return off + 4 <= n ? *(const u32 *)(p + off) : 0;
}

/* ---- state taken from aod_service ---- */

/*
 * Bitmaps handed over by SetDynamicFB: { u32 size, u32 cmd, u32 count, { u32 len, u32 fd, u32, u32 }[count] }.
 * Seen order: type 0 (clock area 1368x1216), 1 (digit strip 276x3970), 2 (wallpaper, full screen), 13 (notification
 * card 884x176), 14 (screen mask, full screen), all RGBA, 4 bytes per pixel.
 */
#define AOD_MAX_FB 8
#define AOD_DBG_FB 5

struct aod_fb_entry {
	u32 len;
	u32 fd;
	u32 res[2];
};

/* SetTimeRect: { u32 size, u32, u32, u32, u32 count, { u32 pos (y << 16 | x), u32 size (h << 16 | w) }[] } */
#define RECT_OFF 0x14
#define RECT_MAX 10

struct aod_state {
	struct dma_buf *fb[AOD_MAX_FB];
	u32 fb_len[AOD_MAX_FB];
	unsigned int nfb;
	/* layout: rect 0 is the clock area (screen coordinates), 1..4 the digit slots (relative to it), 5 the screen */
	u16 rx[RECT_MAX], ry[RECT_MAX], rw[RECT_MAX], rh[RECT_MAX];
	unsigned int nrect;
	u16 digit_w, digit_h;
	s32 tz_min;		/* minutes east of UTC */
	u32 format_12h;
	bool active;
	u32 seq;
	time64_t tick_time;	/* the minute boundary of the last tick (UTC seconds) */
};

static DEFINE_MUTEX(aod_lock);
static struct aod_state st;
static DECLARE_WAIT_QUEUE_HEAD(aod_wq);
static struct wakeup_source *aod_ws;
static struct alarm aod_alarm;
static struct work_struct aod_tick_work;

static void aod_release_fbs(void)
{
	unsigned int i;

	for (i = 0; i < AOD_MAX_FB; i++) {
		if (st.fb[i])
			dma_buf_put(st.fb[i]);
		st.fb[i] = NULL;
		st.fb_len[i] = 0;
	}
	st.nfb = 0;
}

static void aod_set_dynamic_fb(const u8 *p, size_t n)
{
	u32 count = rd32(p, n, 8);
	const struct aod_fb_entry *e = (const void *)(p + 12);
	unsigned int i;

	aod_release_fbs();
	for (i = 0; i < count && i < AOD_MAX_FB && 12 + (i + 1) * sizeof(*e) <= n; i++) {
		struct dma_buf *b = dma_buf_get(e[i].fd);

		if (IS_ERR(b)) {
			pr_warn("aod: fb %u: fd %u is not a dma-buf (%ld)\n", i, e[i].fd, PTR_ERR(b));
			continue;
		}
		if (e[i].len > b->size) {
			pr_warn("aod: fb %u: %u bytes in a %zu byte buffer\n", i, e[i].len, b->size);
			dma_buf_put(b);
			continue;
		}
		st.fb[i] = b;
		st.fb_len[i] = e[i].len;
	}
	st.nfb = i;
	pr_info("aod: %u bitmaps (%u %u %u ...)\n", st.nfb, st.fb_len[0], st.fb_len[1], st.fb_len[2]);
}

static void aod_set_time_rect(const u8 *p, size_t n)
{
	u32 count = min_t(u32, rd32(p, n, 0x10), RECT_MAX);
	unsigned int i;

	for (i = 0; i < count && RECT_OFF + 8 * (i + 1) <= n; i++) {
		u32 pos = rd32(p, n, RECT_OFF + 8 * i), size = rd32(p, n, RECT_OFF + 8 * i + 4);

		st.rx[i] = pos & 0xffff;
		st.ry[i] = pos >> 16;
		st.rw[i] = size & 0xffff;
		st.rh[i] = size >> 16;
	}
	st.nrect = i;
}

/*
 * local time for the display: the minute of the last tick (the alarm can run a few milliseconds before the wall
 * clock reaches the boundary), or now rounded to the nearest minute
 */
static void aod_local_time(u32 *hour, u32 *minute)
{
	time64_t t = (st.tick_time ? st.tick_time : ktime_get_real_seconds() + 30) + (time64_t)st.tz_min * 60;
	u32 m = (u32)(((t % 86400) + 86400) % 86400 / 60);

	*hour = m / 60;
	*minute = m % 60;
	if (st.format_12h) {
		*hour %= 12;
		if (*hour == 0)
			*hour = 12;
	}
}

/* ---- minute tick ---- */

static void aod_arm_next_minute(void)
{
	/* +1: a tick that runs just before the boundary it was set for must not set the same boundary again */
	time64_t now = ktime_get_real_seconds() + 1;
	time64_t next = (now / 60 + 1) * 60;

	alarm_start_timer(&aod_alarm, ktime_set(next, 0), false);
}

static void aod_alarm_fn(struct alarm *a, ktime_t now)
{
	/* keep the phone awake until the composer has shown the new minute (or the timeout) */
	pm_wakeup_ws_event(aod_ws, AOD_DISP_TIMEOUT_MS, true);
	schedule_work(&aod_tick_work);
}

static void aod_tick(struct work_struct *w)
{
	u32 h, m;

	mutex_lock(&aod_lock);
	if (!st.active) {
		mutex_unlock(&aod_lock);
		__pm_relax(aod_ws);
		return;
	}
	st.seq++;
	/* the boundary this alarm was set for, to the nearest minute */
	st.tick_time = (ktime_divns(alarm_get_expires(&aod_alarm), NSEC_PER_SEC) + 30) / 60 * 60;
	aod_local_time(&h, &m);
	aod_arm_next_minute();
	mutex_unlock(&aod_lock);
	if (trace)
		pr_info("aod: tick %02u:%02u\n", h, m);
	wake_up_interruptible(&aod_wq);
}

static void aod_set_active(bool on)
{
	if (st.active == on)
		return;
	st.active = on;
	st.tick_time = 0;
	if (on) {
		aod_arm_next_minute();
	} else {
		alarm_try_to_cancel(&aod_alarm);
		__pm_relax(aod_ws);
	}
	pr_info("aod: always-on screen %s\n", on ? "up, minute ticks on" : "down");
}

/* ---- /dev/aod: aod_service ---- */

static long aod_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	size_t n = 0, last;
	u32 size = 0;
	u8 *buf;

	if (_IOC_TYPE(cmd) != AOD_MAGIC) {
		pr_info("aod: %s[%d] foreign ioctl 0x%08x\n", current->comm, task_pid_nr(current), cmd);
		return -ENOTTY;
	}
	buf = kzalloc(PAYLOAD_MAX, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	/* every payload starts with its own size in bytes */
	if (arg && !get_user(size, (const u32 __user *)arg))
		n = copy_some(buf, (const void __user *)arg, clamp_t(u32, size, 4, PAYLOAD_MAX));
	if (trace) {
		for (last = min_t(size_t, n, dump_max); last > 0 && !buf[last - 1]; last--)
			;
		pr_info("aod: %s[%d] %s 0x%02x size %u\n", current->comm, task_pid_nr(current), aod_name(nr), nr,
			arg ? size : 0);
		if (last)
			print_hex_dump(KERN_INFO, "aod:   ", DUMP_PREFIX_OFFSET, 32, 4, buf, ALIGN(last, 4), false);
	}

	mutex_lock(&aod_lock);
	switch (nr) {
	case 0x01:	/* AodStart */
	case 0x04:	/* AodResume */
		aod_set_active(true);
		break;
	case 0x19:	/* AodPause: the screen comes on */
		aod_set_active(false);
		break;
	case 0x07:	/* SetTimeInfo: { size, cmd, u64 time, s32 tz, s32 second tz, u32 format, u32 dual } */
		if (n >= 28) {
			st.tz_min = (s32)rd32(buf, n, 16);
			st.format_12h = rd32(buf, n, 24) != 0;
		}
		break;
	case 0x08:	/* SetTimeDataSize: { size, cmd, u32, u32 digit (h << 16 | w), ... } */
		if (n >= 16) {
			st.digit_w = rd32(buf, n, 12) & 0xffff;
			st.digit_h = rd32(buf, n, 12) >> 16;
		}
		break;
	case 0x09:	/* SetTimeRect */
		aod_set_time_rect(buf, n);
		break;
	case 0x16:	/* SetDynamicFB */
		aod_set_dynamic_fb(buf, n);
		break;
	case 0x17:	/* ReleaseIonBitmapBuffer */
		aod_set_active(false);
		aod_release_fbs();
		break;
	case 0x21:	/* GetAodShowStatus: { size, cmd, out status, out ... }: report the AOD as showing */
		if (n >= 16) {
			u32 out[2] = { 1, 1 };

			if (copy_to_user((u8 __user *)arg + 8, out, sizeof(out)))
				pr_warn("aod: GetAodShowStatus: cannot write the result\n");
		}
		break;
	}
	mutex_unlock(&aod_lock);
	kfree(buf);
	return 0;
}

static int aod_open(struct inode *i, struct file *f)
{
	if (trace)
		pr_info("aod: open by %s[%d]\n", current->comm, task_pid_nr(current));
	return 0;
}

static int aod_release(struct inode *i, struct file *f)
{
	if (trace)
		pr_info("aod: close by %s[%d]\n", current->comm, task_pid_nr(current));
	return 0;
}

static const struct file_operations aod_fops = {
	.owner = THIS_MODULE,
	.open = aod_open,
	.release = aod_release,
	.unlocked_ioctl = aod_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice aod_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "aod",
	.fops = &aod_fops,
	.mode = 0660,
};

/* ---- /dev/aod_display: the composer ---- */

struct aod_disp_file {
	u32 seen_seq;
};

static int aod_disp_open(struct inode *i, struct file *f)
{
	struct aod_disp_file *df = kzalloc(sizeof(*df), GFP_KERNEL);

	if (!df)
		return -ENOMEM;
	mutex_lock(&aod_lock);
	df->seen_seq = st.seq;
	mutex_unlock(&aod_lock);
	f->private_data = df;
	return 0;
}

static int aod_disp_release(struct inode *i, struct file *f)
{
	kfree(f->private_data);
	return 0;
}

static __poll_t aod_disp_poll(struct file *f, poll_table *wait)
{
	struct aod_disp_file *df = f->private_data;

	poll_wait(f, &aod_wq, wait);
	return READ_ONCE(st.seq) != df->seen_seq ? EPOLLIN | EPOLLRDNORM : 0;
}

static void aod_fill_info(struct aod_disp_info *in)
{
	unsigned int k;

	memset(in, 0, sizeof(*in));
	in->seq = st.seq;
	in->active = st.active && st.nrect >= 5 && st.nfb >= 3;
	aod_local_time(&in->hour, &in->minute);
	in->format_12h = st.format_12h;
	if (st.nrect >= 6) {
		in->screen_w = st.rw[5];
		in->screen_h = st.rh[5];
	}
	in->clock_x = st.rx[0];
	in->clock_y = st.ry[0];
	in->clock_w = st.rw[0];
	in->clock_h = st.rh[0];
	for (k = 0; k < AOD_DISP_SLOTS && 1 + k < st.nrect; k++) {
		in->slot_x[k] = st.rx[0] + st.rx[1 + k];
		in->slot_y[k] = st.ry[0] + st.ry[1 + k];
	}
	in->digit_w = st.digit_w;
	in->digit_h = st.digit_h;
	for (k = 0; k < 3; k++)
		in->fb_len[k] = st.fb[k] ? st.fb_len[k] : 0;
}

static long aod_disp_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct aod_disp_file *df = f->private_data;
	struct aod_disp_info in;
	struct aod_disp_fb_req req;
	long ret = 0;

	switch (cmd) {
	case AOD_DISP_INFO:
		mutex_lock(&aod_lock);
		aod_fill_info(&in);
		df->seen_seq = in.seq;
		mutex_unlock(&aod_lock);
		return copy_to_user((void __user *)arg, &in, sizeof(in)) ? -EFAULT : 0;
	case AOD_DISP_GET_FB:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		mutex_lock(&aod_lock);
		if (req.index >= 3 || !st.fb[req.index]) {
			ret = -ENOENT;
		} else {
			get_dma_buf(st.fb[req.index]);
			req.fd = dma_buf_fd(st.fb[req.index], O_RDONLY | O_CLOEXEC);
			if (req.fd < 0) {
				dma_buf_put(st.fb[req.index]);
				ret = req.fd;
			}
			req.len = st.fb_len[req.index];
		}
		mutex_unlock(&aod_lock);
		if (ret)
			return ret;
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	case AOD_DISP_DONE:
		__pm_relax(aod_ws);
		return 0;
	}
	return -ENOTTY;
}

static const struct file_operations aod_disp_fops = {
	.owner = THIS_MODULE,
	.open = aod_disp_open,
	.release = aod_disp_release,
	.poll = aod_disp_poll,
	.unlocked_ioctl = aod_disp_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice aod_disp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "aod_display",
	.fops = &aod_disp_fops,
	.mode = 0660,
};

/* ---- debug: /sys/kernel/aod_emu/fbN (dump_fbs=1) gives bitmap N as aod_service drew it ---- */

static ssize_t aod_fb_sysfs_read(struct file *f, struct kobject *kobj, const struct bin_attribute *attr,
				 char *out, loff_t off, size_t len)
{
	unsigned int idx = (uintptr_t)attr->private;
	struct iosys_map map;
	struct dma_buf *b;
	ssize_t ret;

	mutex_lock(&aod_lock);
	b = idx < AOD_MAX_FB ? st.fb[idx] : NULL;
	if (!b || off >= b->size) {
		mutex_unlock(&aod_lock);
		return 0;
	}
	len = min_t(size_t, len, b->size - off);
	ret = dma_buf_begin_cpu_access(b, DMA_FROM_DEVICE);
	if (!ret)
		ret = dma_buf_vmap_unlocked(b, &map);
	if (!ret) {
		memcpy(out, map.vaddr + off, len);
		ret = len;
		dma_buf_vunmap_unlocked(b, &map);
		dma_buf_end_cpu_access(b, DMA_FROM_DEVICE);
	}
	mutex_unlock(&aod_lock);
	return ret;
}

static struct kobject *aod_kobj;
static struct bin_attribute aod_fb_attr[AOD_DBG_FB];
static char aod_fb_names[AOD_DBG_FB][8];

static void aod_debug_files(void)
{
	unsigned int k;

	aod_kobj = kobject_create_and_add("aod_emu", kernel_kobj);
	for (k = 0; aod_kobj && k < AOD_DBG_FB; k++) {
		snprintf(aod_fb_names[k], sizeof(aod_fb_names[k]), "fb%u", k);
		sysfs_bin_attr_init(&aod_fb_attr[k]);
		aod_fb_attr[k].attr.name = aod_fb_names[k];
		aod_fb_attr[k].attr.mode = 0444;
		aod_fb_attr[k].read = aod_fb_sysfs_read;
		aod_fb_attr[k].private = (void *)(uintptr_t)k;
		if (sysfs_create_bin_file(aod_kobj, &aod_fb_attr[k]))
			pr_warn("aod: no /sys/kernel/aod_emu/%s\n", aod_fb_names[k]);
	}
}

static int __init aod_init(void)
{
	int ret = aod_heap_create();

	if (ret)
		pr_err("aod: aod_heap not registered: %d\n", ret);
	aod_ws = wakeup_source_register(NULL, "aod_emu");
	if (!aod_ws)
		return -ENOMEM;
	alarm_init(&aod_alarm, ALARM_REALTIME, aod_alarm_fn);
	INIT_WORK(&aod_tick_work, aod_tick);
	ret = misc_register(&aod_misc);
	if (ret)
		return ret;
	ret = misc_register(&aod_disp_misc);
	if (ret)
		pr_err("aod: no /dev/aod_display: %d\n", ret);
	if (dump_fbs)
		aod_debug_files();
	pr_info("aod: /dev/aod and /dev/aod_display ready\n");
	return 0;
}

/* no module_exit: a dma-buf heap cannot be removed again, so the module stays loaded */
module_init(aod_init);
MODULE_DESCRIPTION("/dev/aod for HarmonyOS aod_service (Huawei sensorhub AOD emulation)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");
