// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2014 Broadcom Corporation
 * Port to Linux 7.3 for the Galaxy S8+ (dream2lte): hmos2dream2lte.
 *
 * The BBD (Broadcom Bridge Driver): the link between the BCM4774 location/sensor hub (SPI, bcm_gps_spi.c), Broadcom's
 * lhd daemon and the sensor hub client.
 *
 *  /dev/bbd_control  lhd <-> BBD: control strings (ESW:READY, SSI:PassThru=1, BBD:RESET_REQ...)
 *  /dev/bbd_sensor   BBD -> lhd: sensor hub commands to send to the chip ({u16 size, payload} records)
 *  /dev/bbd_patch    the chip's RAM patch for lhd (firmware file BBD_PATCH_FW, Samsung's bbd_patch_file_dream_p.h)
 *  /dev/bbd_shmd     the sensor hub client (in Samsung's kernel the SSP driver; here userspace, the HarmonyOS sensor
 *                    service): read = sensor hub packets from the chip, write = one command packet per write()
 *
 * Sensor hub packets from the chip are taken out of the LH stream in the kernel (bbd_rpc_lh.c) and never reach lhd.
 */
#include <linux/module.h>
#include <linux/device.h>
#include <linux/cdev.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/circ_buf.h>
#include <linux/fs.h>
#include <linux/pm_wakeup.h>
#include <linux/suspend.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/firmware.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/uaccess.h>

#include "bbd.h"

#define BBD_PATCH_FW "bcm4774_patch.txt"

static char *patch_fw = BBD_PATCH_FW;
module_param(patch_fw, charp, 0444);
MODULE_PARM_DESC(patch_fw, "firmware file with the chip's RAM patch (lhd reads it from /dev/bbd_patch)");

extern bool ssi_dbg;

#define BBD_BUFF_SIZE (PAGE_SIZE * 2)
struct bbd_cdev_priv {
	const char *name;
	struct cdev dev;
	bool busy;
	struct circ_buf read_buf;	/* the reader (lhd or the sensor client) reads from here */
	struct mutex lock;		/* for read_buf */
	char _read_buf[BBD_BUFF_SIZE];
	char write_buf[BBD_BUFF_SIZE];
	wait_queue_head_t poll_wait;
};

/* lhd killer: when the chip stops answering, kill lhd so that init restarts it and it resets the chip */
struct lhd_killer {
	bool enabled;
	long timeout_sec;
	struct task_struct *lhd;
	bool resetting;
	bool timer_enabled;
	struct timer_list timer;
	struct work_struct work;
	struct workqueue_struct *workq;
	spinlock_t lock;
};

struct bbd_device {
	struct class *class;
	dev_t devt;
	struct device *ctl_dev;		/* sysfs attributes live here (/sys/class/bbd/bbd_control) */
	struct bbd_cdev_priv priv[BBD_DEVICE_INDEX];
	struct wakeup_source *bbd_ws;
	struct wakeup_source *patch_ws;
	bool db;
	bool mcu_ready;
	void *ssp_priv;
	bbd_callbacks *ssp_cb;
	struct lhd_killer lk;
	const struct firmware *patch;
	struct mutex patch_lock;
};

static const char *bbd_dev_name[BBD_DEVICE_INDEX] = {
	"bbd_shmd",
	"bbd_sensor",
	"bbd_control",
	"bbd_patch",
};

static struct bbd_device bbd;

ssize_t bbd_on_read(unsigned int minor, const unsigned char *buf, size_t size);
void bbd_log_hex(const char *intro, const unsigned char *data, unsigned long len);

/* ---- lhd killer ---- */

static void bbd_lk_work(struct work_struct *work)
{
	if (bbd.lk.timer_enabled)
		bbd_mcu_reset();
}

static void bbd_lk_timer_func(struct timer_list *t)
{
	if (bbd.lk.workq)
		queue_work(bbd.lk.workq, &bbd.lk.work);
}

static void bbd_enable_lk(void)
{
	pr_info("bbd: lhd killer armed, %ld s\n", bbd.lk.timeout_sec);
	if (bbd.lk.timer_enabled)
		timer_delete_sync(&bbd.lk.timer);
	mod_timer(&bbd.lk.timer, jiffies + HZ * bbd.lk.timeout_sec);
	bbd.lk.timer_enabled = true;
}

static void bbd_disable_lk(void)
{
	if (!bbd.lk.timer_enabled)
		return;
	timer_delete_sync(&bbd.lk.timer);
	bbd.lk.timer_enabled = false;
}

static void bbd_init_lk(void)
{
	memset(&bbd.lk, 0, sizeof(bbd.lk));
	bbd.lk.enabled = true;
	bbd.lk.timeout_sec = 10;
	bbd.lk.workq = create_singlethread_workqueue("bbd_lhd_killer");
	spin_lock_init(&bbd.lk.lock);
	INIT_WORK(&bbd.lk.work, bbd_lk_work);
	timer_setup(&bbd.lk.timer, bbd_lk_timer_func, 0);
}

/* ---- interface for the sensor hub client ---- */

void bbd_register(void *priv, bbd_callbacks *cb)
{
	bbd.ssp_priv = priv;
	bbd.ssp_cb = cb;
}

/* a command packet for the sensor hub: queued on /dev/bbd_sensor, lhd wraps it into RPC and sends it to the chip */
ssize_t bbd_send_packet(unsigned char *buf, size_t size)
{
	struct sensor_pkt {
		unsigned short size;
		unsigned char buf[1022];	/* SSP packets are below 1 KB */
	} __packed pkt;

	if (size > sizeof(pkt.buf))
		return -EINVAL;
	pkt.size = (unsigned short)size;
	memcpy(pkt.buf, buf, size);
	return bbd_on_read(BBD_MINOR_SENSOR, (unsigned char *)&pkt, size + 2);
}

/* reset the chip: kill lhd (init restarts it, it powers the chip off and on and loads the patch again) */
int bbd_mcu_reset(void)
{
	int ret;

	pr_info("bbd: reset request from the sensor hub\n");
	if (bbd.ssp_cb && bbd.ssp_cb->on_mcu_reset)
		bbd.ssp_cb->on_mcu_reset(bbd.ssp_priv);

	if (!bbd.lk.enabled)
		return bbd_on_read(BBD_MINOR_CONTROL, BBD_CTRL_RESET_REQ, strlen(BBD_CTRL_RESET_REQ) + 1);

	spin_lock(&bbd.lk.lock);
	if (!bbd.lk.lhd || bbd.lk.resetting) {
		pr_err("bbd: no lhd to reset the chip, or already resetting\n");
		ret = -1;
	} else {
		bbd.lk.resetting = true;
		ret = send_sig(SIGKILL, bbd.lk.lhd, 0);
	}
	spin_unlock(&bbd.lk.lock);
	return ret;
}

/* ---- control strings from lhd ---- */

static void bbd_set_ready(bool ready)
{
	bbd.mcu_ready = ready;
	if (bbd.ssp_cb && bbd.ssp_cb->on_mcu_ready)
		bbd.ssp_cb->on_mcu_ready(bbd.ssp_priv, ready);
	if (bbd.ctl_dev)
		sysfs_notify(&bbd.ctl_dev->kobj, NULL, "mcu_ready");
}

ssize_t bbd_control(const char *buf, ssize_t len)
{
	pr_info("bbd: control \"%s\"\n", buf);

	if (strstr(buf, ESW_CTRL_READY)) {
		bbd_set_ready(true);
		__pm_relax(bbd.patch_ws);
	} else if (strstr(buf, ESW_CTRL_NOTREADY)) {
		struct circ_buf *circ = &bbd.priv[BBD_MINOR_SENSOR].read_buf;

		circ->head = circ->tail = 0;
		bbd_set_ready(false);
		__pm_relax(bbd.patch_ws);
	} else if (strstr(buf, ESW_CTRL_CRASHED)) {
		struct circ_buf *circ = &bbd.priv[BBD_MINOR_SENSOR].read_buf;

		circ->head = circ->tail = 0;
		bbd_set_ready(false);
		if (bbd.ssp_cb && bbd.ssp_cb->on_control)
			bbd.ssp_cb->on_control(bbd.ssp_priv, buf);
	} else if (strstr(buf, BBD_CTRL_SSI_PATCH_BEGIN)) {
		__pm_stay_awake(bbd.patch_ws);
	} else if (strstr(buf, BBD_CTRL_DEBUG_OFF)) {
		bbd.db = false;
	} else if (strstr(buf, SSI_DEBUG_ON)) {
		ssi_dbg = true;
	} else if (strstr(buf, SSI_DEBUG_OFF)) {
		ssi_dbg = false;
	} else if (strstr(buf, BBD_CTRL_PASSTHRU_ON)) {
		bbd_enable_lk();
	} else if (strstr(buf, BBD_CTRL_PASSTHRU_OFF)) {
		bbd_disable_lk();
	} else if (bbd.ssp_cb && bbd.ssp_cb->on_control) {
		bbd.ssp_cb->on_control(bbd.ssp_priv, buf);
	}
	return len;
}

/* ---- character devices ---- */

static int bbd_common_open(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);
	struct circ_buf *circ;

	if (minor >= BBD_DEVICE_INDEX)
		return -ENODEV;
	if (bbd.priv[minor].busy && minor != BBD_MINOR_CONTROL)
		return -EBUSY;
	bbd.priv[minor].busy = true;
	circ = &bbd.priv[minor].read_buf;
	circ->head = circ->tail = 0;
	filp->private_data = &bbd;
	pr_info("bbd: %s opened by %s[%d]\n", bbd.priv[minor].name, current->comm, task_pid_nr(current));

	if (minor == BBD_MINOR_SENSOR) {
		spin_lock(&bbd.lk.lock);
		bbd.lk.lhd = current;
		bbd.lk.resetting = false;
		spin_unlock(&bbd.lk.lock);
	}
	return 0;
}

static int bbd_common_release(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);

	bbd.priv[minor].busy = false;
	if (minor == BBD_MINOR_SENSOR) {
		spin_lock(&bbd.lk.lock);
		bbd.lk.lhd = NULL;
		spin_unlock(&bbd.lk.lock);
	}
	pr_info("bbd: %s closed\n", bbd.priv[minor].name);
	return 0;
}

static ssize_t bbd_common_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	unsigned int minor = iminor(file_inode(filp));
	struct circ_buf *circ = &bbd.priv[minor].read_buf;
	size_t rd_size = 0;

	mutex_lock(&bbd.priv[minor].lock);
	while (size > 0 && CIRC_CNT(circ->head, circ->tail, BBD_BUFF_SIZE)) {
		size_t cnt_to_end = CIRC_CNT_TO_END(circ->head, circ->tail, BBD_BUFF_SIZE);
		size_t copied = min(cnt_to_end, size);

		if (copy_to_user(buf + rd_size, circ->buf + circ->tail, copied)) {
			mutex_unlock(&bbd.priv[minor].lock);
			return -EFAULT;
		}
		size -= copied;
		rd_size += copied;
		circ->tail = (circ->tail + copied) & (BBD_BUFF_SIZE - 1);
	}
	mutex_unlock(&bbd.priv[minor].lock);
	return rd_size;
}

static ssize_t bbd_common_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	unsigned int minor = iminor(file_inode(filp));

	if (size >= BBD_BUFF_SIZE)
		return -EINVAL;
	if (copy_from_user(bbd.priv[minor].write_buf, buf, size))
		return -EFAULT;
	bbd.priv[minor].write_buf[size] = 0;
	return size;
}

static __poll_t bbd_common_poll(struct file *filp, poll_table *wait)
{
	unsigned int minor = iminor(file_inode(filp));
	struct circ_buf *circ = &bbd.priv[minor].read_buf;

	poll_wait(filp, &bbd.priv[minor].poll_wait, wait);
	return CIRC_CNT(circ->head, circ->tail, BBD_BUFF_SIZE) ? EPOLLIN | EPOLLRDNORM : 0;
}

static ktime_t bbd_sensor_time;

/* a sensor hub packet from the chip (bbd_rpc_lh.c): to the client */
ssize_t bbd_sensor_write(const unsigned char *buf, size_t size)
{
	bbd_sensor_time = ktime_get_boottime();
	if (bbd.ssp_cb && bbd.ssp_cb->on_packet)
		bbd.ssp_cb->on_packet(bbd.ssp_priv, buf, size);
	else
		bbd_on_read(BBD_MINOR_SHMD, buf, size);
	return size;
}

static ssize_t bbd_control_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	unsigned int minor = iminor(file_inode(filp));
	ssize_t len = bbd_common_write(filp, buf, size, ppos);

	if (len <= 0)
		return len;
	return bbd_control(bbd.priv[minor].write_buf, len);
}

/* /dev/bbd_shmd write: one command packet for the sensor hub */
static ssize_t bbd_shmd_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	unsigned char pkt[1022];

	if (size == 0 || size > sizeof(pkt))
		return -EINVAL;
	if (copy_from_user(pkt, buf, size))
		return -EFAULT;
	if (!bbd.priv[BBD_MINOR_SENSOR].busy)
		return -EAGAIN;		/* lhd is not running */
	return bbd_send_packet(pkt, size) < 0 ? -ENOSPC : size;
}

static int bbd_patch_open(struct inode *inode, struct file *filp)
{
	int ret;

	mutex_lock(&bbd.patch_lock);
	if (!bbd.patch) {
		ret = request_firmware(&bbd.patch, patch_fw, bbd.ctl_dev);
		if (ret) {
			pr_err("bbd: no chip patch %s: %d\n", patch_fw, ret);
			bbd.patch = NULL;
			mutex_unlock(&bbd.patch_lock);
			return ret;
		}
		pr_info("bbd: chip patch %s, %zu bytes\n", patch_fw, bbd.patch->size);
	}
	mutex_unlock(&bbd.patch_lock);
	return bbd_common_open(inode, filp);
}

static ssize_t bbd_patch_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	const struct firmware *fw = bbd.patch;

	if (!fw)
		return -ENODEV;
	return simple_read_from_buffer(buf, size, ppos, fw->data, fw->size);
}

static const struct file_operations bbd_fops[BBD_DEVICE_INDEX] = {
	[BBD_MINOR_SHMD] = {
		.owner = THIS_MODULE,
		.open = bbd_common_open,
		.release = bbd_common_release,
		.read = bbd_common_read,
		.write = bbd_shmd_write,
		.poll = bbd_common_poll,
	},
	[BBD_MINOR_SENSOR] = {
		.owner = THIS_MODULE,
		.open = bbd_common_open,
		.release = bbd_common_release,
		.read = bbd_common_read,
		.poll = bbd_common_poll,
	},
	[BBD_MINOR_CONTROL] = {
		.owner = THIS_MODULE,
		.open = bbd_common_open,
		.release = bbd_common_release,
		.read = bbd_common_read,
		.write = bbd_control_write,
		.poll = bbd_common_poll,
	},
	[BBD_MINOR_PATCH] = {
		.owner = THIS_MODULE,
		.open = bbd_patch_open,
		.release = bbd_common_release,
		.read = bbd_patch_read,
		.llseek = default_llseek,
	},
};

/* ---- sysfs: /sys/class/bbd/bbd_control/ ---- */

static ssize_t bbd_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	char cmd[128];

	strscpy(cmd, buf, sizeof(cmd));
	bbd_control(cmd, strlen(cmd) + 1);
	return len;
}

static ssize_t mcu_ready_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", bbd.mcu_ready);
}

static ssize_t lk_timeout_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	int status = kstrtol(buf, 0, &bbd.lk.timeout_sec);

	if (bbd.lk.timeout_sec < 10)
		bbd.lk.timeout_sec = 10;
	return status ? : len;
}

static ssize_t lk_timeout_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%ld\n", bbd.lk.timeout_sec);
}

static ssize_t lk_enable_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	if (len)
		bbd.lk.enabled = buf[0] != '0';
	return len;
}

static ssize_t lk_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", bbd.lk.enabled);
}

static ssize_t debug_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	bbd.db = len && buf[0] != '0';
	return len;
}

static ssize_t debug_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", bbd.db);
}

static struct device_attribute dev_attr_bbd = __ATTR(bbd, 0220, NULL, bbd_store);
static DEVICE_ATTR_RO(mcu_ready);
static DEVICE_ATTR_RW(lk_timeout);
static DEVICE_ATTR_RW(lk_enable);
static DEVICE_ATTR_RW(debug);

static struct attribute *bbd_attrs[] = {
	&dev_attr_bbd.attr,
	&dev_attr_mcu_ready.attr,
	&dev_attr_lk_timeout.attr,
	&dev_attr_lk_enable.attr,
	&dev_attr_debug.attr,
	NULL
};

static const struct attribute_group bbd_group = {
	.attrs = bbd_attrs,
};

/* ---- helpers ---- */

void bbd_log_hex(const char *intro, const unsigned char *data, unsigned long len)
{
	if (likely(!bbd.db))
		return;
	print_hex_dump(KERN_INFO, intro ? intro : "bbd: ", DUMP_PREFIX_OFFSET, 32, 1, data, len, false);
}

/* push data into the read buffer of a BBD device */
ssize_t bbd_on_read(unsigned int minor, const unsigned char *buf, size_t size)
{
	struct circ_buf *circ = &bbd.priv[minor].read_buf;
	size_t wr_size = 0;

	bbd_log_hex(bbd_dev_name[minor], buf, size);
	mutex_lock(&bbd.priv[minor].lock);
	if (CIRC_SPACE(circ->head, circ->tail, BBD_BUFF_SIZE) < size) {
		pr_err_ratelimited("bbd: %s read buffer full, dropping %zu bytes\n", bbd_dev_name[minor], size);
		goto skip;
	}
	while (size > 0) {
		size_t space_to_end = CIRC_SPACE_TO_END(circ->head, circ->tail, BBD_BUFF_SIZE);
		size_t copied = min(space_to_end, size);

		memcpy(circ->buf + circ->head, buf + wr_size, copied);
		size -= copied;
		wr_size += copied;
		circ->head = (circ->head + copied) & (BBD_BUFF_SIZE - 1);
	}
skip:
	mutex_unlock(&bbd.priv[minor].lock);
	wake_up(&bbd.priv[minor].poll_wait);
	return wr_size;
}

/* ---- PM ---- */

static int bbd_notifier(struct notifier_block *nb, unsigned long event, void *data)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		mdelay(20);
		break;
	case PM_POST_SUSPEND:
		pm_wakeup_ws_event(bbd.bbd_ws, 500, false);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block bbd_notifier_block = {
	.notifier_call = bbd_notifier,
};

/* ---- init ---- */

int bbd_init(struct device *dev)
{
	int minor, ret;

	memset(&bbd, 0, sizeof(bbd));
	mutex_init(&bbd.patch_lock);
	bbd_init_lk();
	bbd.bbd_ws = wakeup_source_register(dev, "bbd");
	bbd.patch_ws = wakeup_source_register(dev, "bbd_patch");

	bbd.class = class_create("bbd");
	if (IS_ERR(bbd.class))
		return PTR_ERR(bbd.class);
	ret = alloc_chrdev_region(&bbd.devt, 0, BBD_DEVICE_INDEX, "bbd");
	if (ret)
		goto free_class;

	for (minor = 0; minor < BBD_DEVICE_INDEX; minor++) {
		dev_t devno = MKDEV(MAJOR(bbd.devt), minor);
		struct device *d;

		bbd.priv[minor].name = bbd_dev_name[minor];
		bbd.priv[minor].read_buf.buf = bbd.priv[minor]._read_buf;
		init_waitqueue_head(&bbd.priv[minor].poll_wait);
		mutex_init(&bbd.priv[minor].lock);

		cdev_init(&bbd.priv[minor].dev, &bbd_fops[minor]);
		bbd.priv[minor].dev.owner = THIS_MODULE;
		ret = cdev_add(&bbd.priv[minor].dev, devno, 1);
		if (ret)
			goto free_devs;
		d = device_create(bbd.class, dev, devno, NULL, "%s", bbd_dev_name[minor]);
		if (IS_ERR(d)) {
			cdev_del(&bbd.priv[minor].dev);
			ret = PTR_ERR(d);
			goto free_devs;
		}
		if (minor == BBD_MINOR_CONTROL)
			bbd.ctl_dev = d;
	}

	ret = sysfs_create_group(&bbd.ctl_dev->kobj, &bbd_group);
	if (ret)
		pr_warn("bbd: no sysfs attributes: %d\n", ret);
	register_pm_notifier(&bbd_notifier_block);
	pr_info("bbd: /dev/bbd_{shmd,sensor,control,patch} ready\n");
	return 0;

free_devs:
	while (--minor >= 0) {
		device_destroy(bbd.class, MKDEV(MAJOR(bbd.devt), minor));
		cdev_del(&bbd.priv[minor].dev);
	}
	unregister_chrdev_region(bbd.devt, BBD_DEVICE_INDEX);
free_class:
	class_destroy(bbd.class);
	return ret;
}

void bbd_exit(void)
{
	int minor;

	unregister_pm_notifier(&bbd_notifier_block);
	bbd_disable_lk();
	if (bbd.lk.workq)
		destroy_workqueue(bbd.lk.workq);
	sysfs_remove_group(&bbd.ctl_dev->kobj, &bbd_group);
	for (minor = 0; minor < BBD_DEVICE_INDEX; minor++) {
		device_destroy(bbd.class, MKDEV(MAJOR(bbd.devt), minor));
		cdev_del(&bbd.priv[minor].dev);
	}
	unregister_chrdev_region(bbd.devt, BBD_DEVICE_INDEX);
	class_destroy(bbd.class);
	release_firmware(bbd.patch);
	wakeup_source_unregister(bbd.bbd_ws);
	wakeup_source_unregister(bbd.patch_ws);
}
