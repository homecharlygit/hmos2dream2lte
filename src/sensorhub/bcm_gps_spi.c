/******************************************************************************
 * Copyright (C) 2015 Broadcom Corporation
 *
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation version 2.
 *
 * This program is distributed "as is" WITHOUT ANY WARRANTY of any
 * kind, whether express or implied; without even the implied warranty
 * of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * Port to Linux 7.3 for the Galaxy S8+ (dream2lte), hmos2dream2lte: GPIO descriptors, wakeup sources, and the chip's
 * two power lines (vendor: the "sensorhub" and "gps" drivers) as sysfs files of the SPI device for lhd
 * (mcu_power, gps_pwr_en).
 ******************************************************************************/

#include <linux/module.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/clk.h>
#include <linux/spi/spi.h>
#include <linux/circ_buf.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/pm_wakeup.h>
#include <linux/suspend.h>
#include <linux/kernel.h>
#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/platform_data/spi-s3c64xx.h>
#include <linux/delay.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>

#include "bbd.h"

#define WORD_BURST_SIZE			4
#define CONFIG_SPI_DMA_BYTES_PER_WORD	4
#define CONFIG_SPI_DMA_BITS_PER_WORD	32

#define SSI_MODE_STREAM		0x00
#define SSI_MODE_DEBUG		0x80

#define SSI_MODE_HALF_DUPLEX	0x00
#define SSI_MODE_FULL_DUPLEX	0x40

#define SSI_WRITE_TRANS		0x00
#define SSI_READ_TRANS		0x20

#define SSI_WRITE_HD (SSI_WRITE_TRANS | SSI_MODE_HALF_DUPLEX)
#define SSI_READ_HD  (SSI_READ_TRANS  | SSI_MODE_HALF_DUPLEX)

#define WORK_TYPE_RX 1
#define WORK_TYPE_TX 2

static void bcm4773_debug_info(void);
bool ssi_dbg;

//--------------------------------------------------------------
//
//			   Structs
//
//--------------------------------------------------------------

#define BCM_SPI_READ_BUF_SIZE	(8*PAGE_SIZE)
#define BCM_SPI_WRITE_BUF_SIZE	(8*PAGE_SIZE)

struct bcm_ssi_tx_frame {
	unsigned char cmd;
	unsigned char data[BCM_SPI_WRITE_BUF_SIZE - 1];
} __attribute__((__packed__));

struct bcm_ssi_rx_frame {
	unsigned char status;
	unsigned char len;
	unsigned char data[BCM_SPI_READ_BUF_SIZE - 2];
} __attribute__((__packed__));

struct bcm_spi_priv;

struct bcm_rxtx_work {
	struct work_struct work;
	int type;
	struct bcm_spi_priv *priv;
};

struct bcm_spi_priv {
	struct spi_device *spi;

	/* Char device stuff */
	struct miscdevice misc;
	bool busy;
	struct circ_buf read_buf;
	struct circ_buf write_buf;
	struct mutex rlock;			/* Lock for read_buf */
	struct mutex wlock;			/* Lock for write_buf */
	char _read_buf[BCM_SPI_READ_BUF_SIZE];
	char _write_buf[BCM_SPI_WRITE_BUF_SIZE];
	wait_queue_head_t poll_wait;		/* for poll */

		/* GPIO pins */
	struct gpio_desc *host_req;	/* chip -> AP: data to read (interrupt) */
	struct gpio_desc *mcu_req;	/* AP -> chip: wake up for a transfer */
	struct gpio_desc *mcu_resp;	/* chip -> AP: awake */
	struct gpio_desc *mcu_pwr;	/* sensor hub power (vendor ssp-pwr-en, lhd's mcu_power) */
	struct gpio_desc *gps_pwr;	/* chip power / standby (vendor GPS_PWR_EN) */
	struct regulator *vdd_mcu;	/* board rev 10: hub supply (S2MPS17 LDO38), lhd's mcu_power */
	bool vdd_mcu_on;

		/* IRQ and its control */
	atomic_t irq_enabled;
	spinlock_t irq_lock;

	/* Work */
	struct bcm_rxtx_work tx_work;
	struct bcm_rxtx_work rx_work;
	struct workqueue_struct *serial_wq;
	atomic_t suspending;

	/* SPI tx/rx buf */
	struct bcm_ssi_tx_frame *tx_buf;
	struct bcm_ssi_rx_frame *rx_buf;

	struct wakeup_source *ws;
};

static struct bcm_spi_priv *g_bcm_gps;

//--------------------------------------------------------------
//
//			   File Operations
//
//--------------------------------------------------------------
static int bcm_spi_open(struct inode *inode, struct file *filp)
{
	/* Initially, file->private_data points device itself and we can get our priv structs from it. */
	struct bcm_spi_priv *priv = container_of(filp->private_data, struct bcm_spi_priv, misc);
	unsigned long int flags;

	pr_info("%s++\n", __func__);

	if (priv->busy)
		return -EBUSY;

	priv->busy = true;

	/* Reset circ buffer */
	priv->read_buf.head = priv->read_buf.tail = 0;
	priv->write_buf.head = priv->write_buf.tail = 0;


	/* Enable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (!atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(priv->spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

	enable_irq_wake(priv->spi->irq);

	filp->private_data = priv;
#ifdef DEBUG_1HZ_STAT
	bbd_enable_stat();
#endif
	pr_info("%s--\n", __func__);
	return 0;
}

static int bcm_spi_release(struct inode *inode, struct file *filp)
{
	struct bcm_spi_priv *priv = filp->private_data;
	unsigned long int flags;

	pr_info("%s++\n", __func__);
	priv->busy = false;

#ifdef DEBUG_1HZ_STAT
	bbd_disable_stat();
#endif
	/* Disable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

	disable_irq_wake(priv->spi->irq);

	pr_info("%s--\n", __func__);
	return 0;
}

static ssize_t bcm_spi_read(struct file *filp, char __user *buf, size_t size, loff_t *ppos)
{
	struct bcm_spi_priv *priv = filp->private_data;
	struct circ_buf *circ = &priv->read_buf;
	size_t rd_size = 0;

	//pr_info("[SSPBBD] %s++\n", __func__);
	mutex_lock(&priv->rlock);

	/* Copy from circ buffer to user
	 * We may require 2 copies from [tail..end] and [end..head]
	 */
	do {
		size_t cnt_to_end = CIRC_CNT_TO_END(circ->head, circ->tail, BCM_SPI_READ_BUF_SIZE);
		size_t copied = min(cnt_to_end, size);

		WARN_ON(copy_to_user(buf + rd_size, (void *) circ->buf + circ->tail, copied));
		size -= copied;
		rd_size += copied;
		circ->tail = (circ->tail + copied) & (BCM_SPI_READ_BUF_SIZE-1);

	} while (size > 0 && CIRC_CNT(circ->head, circ->tail, BCM_SPI_READ_BUF_SIZE));
	mutex_unlock(&priv->rlock);

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_RX_LHD, rd_size);
#endif

	//pr_info("[SSPBBD] %s--(%zd bytes)\n", __func__, rd_size);
	return rd_size;
}

static ssize_t bcm_spi_write(struct file *filp, const char __user *buf, size_t size, loff_t *ppos)
{
	struct bcm_spi_priv *priv = filp->private_data;
	struct circ_buf *circ = &priv->write_buf;
	size_t wr_size = 0;

	//pr_info("[SSPBBD] %s++(%zd bytes)\n", __func__, size);

	mutex_lock(&priv->wlock);
	/* Copy from user into circ buffer
	 * We may require 2 copies from [tail..end] and [end..head]
	 */
	do {
		size_t space_to_end = CIRC_SPACE_TO_END(circ->head, circ->tail, BCM_SPI_WRITE_BUF_SIZE);
		size_t copied = min(space_to_end, size);


		WARN_ON(copy_from_user((void *) circ->buf + circ->head, buf + wr_size, copied));
		size -= copied;
		wr_size += copied;
		circ->head = (circ->head + copied) & (BCM_SPI_WRITE_BUF_SIZE - 1);
	} while (size > 0 && CIRC_SPACE(circ->head, circ->tail, BCM_SPI_WRITE_BUF_SIZE));

	mutex_unlock(&priv->wlock);

	//pr_info("[SSPBBD] %s--(%zd bytes)\n", __func__, wr_size);

	/* kick start rxtx thread */
	/* we don't want to queue work in suspending and shutdown */
	if (!atomic_read(&priv->suspending))
		queue_work(priv->serial_wq, (struct work_struct *)&priv->tx_work);

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_TX_LHD, wr_size);
#endif
	return wr_size;
}

static __poll_t bcm_spi_poll(struct file *filp, poll_table *wait)
{
	struct bcm_spi_priv *priv = filp->private_data;
	struct circ_buf *rd_circ = &priv->read_buf;
	struct circ_buf *wr_circ = &priv->write_buf;
	__poll_t mask = 0;

	poll_wait(filp, &priv->poll_wait, wait);

	if (CIRC_CNT(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE))
		mask |= POLLIN;

	if (CIRC_SPACE(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE))
		mask |= POLLOUT;

	return mask;
}


static const struct file_operations bcm_spi_fops = {
	.owner		  =  THIS_MODULE,
	.open		   =  bcm_spi_open,
	.release		=  bcm_spi_release,
	.read		   =  bcm_spi_read,
	.write		  =  bcm_spi_write,
	.poll		   =  bcm_spi_poll,
};



//--------------------------------------------------------------
//
//			   Misc. functions
//
//--------------------------------------------------------------

/*
 * bcm4773_hello - wakeup chip by toggling mcu_req while monitoring mcu_resp to check if awake
 *
 */
static bool bcm4773_hello(struct bcm_spi_priv *priv)
{
	int count = 0, retries = 0;

	gpiod_set_value(priv->mcu_req, 1);
	while (!gpiod_get_value(priv->mcu_resp)) {
		if (count++ > 100) {
			gpiod_set_value(priv->mcu_req, 0);
			pr_info("[SSPBBD] MCU_REQ_RESP timeout: MCU_RESP not responding to MCU_REQ\n");
			return false;
		}

		mdelay(1);

		/*if awake, done */
		if (gpiod_get_value(priv->mcu_resp))
			break;

		if (count % 20 == 0 && retries++ < 3) {
			gpiod_set_value(priv->mcu_req, 0);
			mdelay(1);
			gpiod_set_value(priv->mcu_req, 1);
			mdelay(1);
		}
	}
	return true;
}

/*
 * bcm4773_bye - set mcu_req low to let chip go to sleep
 *
 */
static void bcm4773_bye(struct bcm_spi_priv *priv)
{
	gpiod_set_value(priv->mcu_req, 0);
}


static unsigned long clock_get_ms(void)
{
	return (unsigned long)ktime_to_ms(ktime_get_boottime());
}


static void pk_log(char *dir, unsigned char *data, int len)
{
	char acB[960];
	char *p = acB;
	int  the_trans = len;
	int i, j, n;

	char ic = 'D';
	char xc = dir[0] == 'r' || dir[0] == 'w' ? 'x':'X';

	if (likely(!ssi_dbg))
		return;

	//FIXME: There is print issue. Printing 7 digits instead of 6 when clock is over 1000000. "% 1000000" added
	// E.g.
	//#999829D w 0x68,	 1: A2
	//#999829D r 0x68,	34: 8D 00 01 52 5F B0 01 B0 00 8E 00 01 53 8B B0 01 B0 00 8F 00 01 54 61 B0 01 B0 00 90 00 01 55 B5
	//		 r			  B0 01
	//#1000001D w 0x68,	 1: A1
	//#1000001D r 0x68,	 1: 00
	n = len;
	p += snprintf(acB, sizeof(acB), "#%06ld%c %2s,	  %5d: ",
			clock_get_ms() % 1000000, ic, dir, n);

	for (i = 0, n = 32; i < len; i = j, n = 32) {
		for (j = i; j < (i + n) && j < len && the_trans != 0; j++, the_trans--)
			p += snprintf(p, sizeof(acB) - (p - acB), "%02X ", data[j]);

		pr_info("%s\n", acB);
		if (j < len) {
			p = acB;
			if (the_trans == 0) {
				dir[0] = xc;
				the_trans--;
			}
			p += snprintf(acB, sizeof(acB), "		 %2s			  ", dir);
		}
	}

	if (i == 0)
		pr_info("%s\n", acB);
}



//--------------------------------------------------------------
//
//			   SSI tx/rx functions
//
//--------------------------------------------------------------
/* bring-up knobs (writable at run time by root): SPI clock and mode override, raw transfer trace */
static unsigned int spi_hz;
module_param(spi_hz, uint, 0644);
MODULE_PARM_DESC(spi_hz, "SPI clock for the chip in Hz (0: the DT's spi-max-frequency)");
static int spi_mode = -1;
module_param(spi_mode, int, 0644);
MODULE_PARM_DESC(spi_mode, "SPI mode 0-3 (-1: the DT's)");
static unsigned int spi_trace;
module_param(spi_trace, uint, 0644);
MODULE_PARM_DESC(spi_trace, "log the next N transfers (first bytes sent and received)");

static int fb_delay = -1;
module_param(fb_delay, int, 0644);
MODULE_PARM_DESC(fb_delay, "SPI controller RX feedback delay 0-3 (-1: the DT's)");

static unsigned int status_mask = 0xff;
module_param(status_mask, uint, 0644);
MODULE_PARM_DESC(status_mask, "SSI read status bits that count as errors (bring-up experiment)");

static void bcm_spi_apply_mode(struct bcm_spi_priv *priv)
{
	struct spi_device *spi = priv->spi;
	int mode = READ_ONCE(spi_mode);

	int fb = READ_ONCE(fb_delay);
	struct s3c64xx_spi_csinfo *cs = spi->controller_data;

	if (fb >= 0 && fb <= 3 && cs && cs->fb_delay != fb) {
		cs->fb_delay = fb;	/* written to FB_CLK_SEL by the controller for every message */
		pr_info("[SSPBBD] SPI feedback delay %d\n", fb);
	}
	if (mode < 0 || mode > 3 || (spi->mode & SPI_MODE_X_MASK) == mode)
		return;
	spi->mode = (spi->mode & ~SPI_MODE_X_MASK) | mode;
	if (spi_setup(spi))
		pr_err("[SSPBBD] spi_setup for mode %d failed\n", mode);
	else
		pr_info("[SSPBBD] SPI mode %d\n", mode);
}

static int bcm_spi_sync(struct bcm_spi_priv *priv, void *tx_buf, void *rx_buf, int len, int bits_per_word)
{
	struct spi_message msg;
	struct spi_transfer xfer;
	int ret;

	ktime_t t0, t1;

	bcm_spi_apply_mode(priv);

	/* Init */
	spi_message_init(&msg);
	memset(&xfer, 0, sizeof(xfer));
	spi_message_add_tail(&xfer, &msg);

	/* Setup */
	msg.spi = priv->spi;
	xfer.len = len;
	xfer.tx_buf = tx_buf;
	xfer.rx_buf = rx_buf;
	if (spi_hz)
		xfer.speed_hz = spi_hz;

	/* Sync */
	pk_log("w", (unsigned char *)xfer.tx_buf, len);
	t0 = ktime_get();
	ret = spi_sync(msg.spi, &msg);
	t1 = ktime_get();
	pk_log("r", (unsigned char *)xfer.rx_buf, len);
	if (spi_trace) {
		struct device *cdev = priv->spi->controller->dev.parent;
		struct clk *c1 = clk_get(cdev, "spi"), *c2 = clk_get(cdev, "spi_busclk0");

		spi_trace--;
		pr_info("[SSPBBD] xfer len %d %u Hz (eff %u, clk spi %lu busclk0 %lu) %lld ns ret %d tx %*ph rx %*ph\n",
			len, xfer.speed_hz, xfer.effective_speed_hz, IS_ERR(c1) ? 0 : clk_get_rate(c1),
			IS_ERR(c2) ? 0 : clk_get_rate(c2), ktime_to_ns(ktime_sub(t1, t0)), ret,
			min(len, 8), tx_buf, min(len, 8), rx_buf);
		if (!IS_ERR(c1))
			clk_put(c1);
		if (!IS_ERR(c2))
			clk_put(c2);
	}

	if (ret)
		pr_err("[SSPBBD} spi_sync error, return=%d\n", ret);

	return ret;
}


static int bcm_ssi_tx(struct bcm_spi_priv *priv, int length)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	int bits_per_word = (length >= 255) ? CONFIG_SPI_DMA_BITS_PER_WORD : 8;
	int ret;

//	pr_info("[SSPBBD]: %s ++ (%d bytes)\n", __func__, length);

	tx->cmd = SSI_WRITE_HD;

	ret = bcm_spi_sync(priv, tx, rx, length + 1, bits_per_word); //1 for tx cmd

//	pr_info("[SSPBBD]: %s --\n", __func__);
	return ret;
}

static int bcm_ssi_rx(struct bcm_spi_priv *priv, size_t *length)
{
	struct bcm_ssi_tx_frame *tx = priv->tx_buf;
	struct bcm_ssi_rx_frame *rx = priv->rx_buf;
	const unsigned char MAX_RX_LEN = 254;

//	pr_info("[SSPBBD]: %s ++\n", __func__);

	memset(tx, 0, sizeof(struct bcm_ssi_tx_frame));
	tx->cmd = SSI_READ_HD;
	rx->status = 0;
	if (bcm_spi_sync(priv, tx, rx, 2, 8))  // 2 for rx status + len
		return -1;

	/* Check Sanity */
	if (rx->status & status_mask) {
		pr_err_ratelimited("[SSPBBD] spi_sync error, status = 0x%02X\n", rx->status);
		return -1;
	}

	if (rx->len == 0) {
		rx->len = MAX_RX_LEN;
		pr_err("[SSPBBD] rx->len is still read to 0. set MAX_RX_LEN\n");
	}

	/* Max SSI payload length 255 and max SPI transfer size is 255+2 = 257 which will require DMA
	 * But, we don't want DMA because sometimes it's buggy. So, limit max payload to 254
	 */
	*length = min(MAX_RX_LEN, rx->len);
	if (bcm_spi_sync(priv, tx, rx, *length + 2, 8)) // 2 for rx status + len
		return -1;

	/* Check Sanity */
	if (rx->status & status_mask) {
		pr_err_ratelimited("[SSPBBD] spi_sync error, status = 0x%02X\n", rx->status);
		return -1;
	}

	if (rx->len < *length) {
		//pr_err("[SSPBBD]: %s read error. Expected %zd but read %d\n", __func__, *length, rx->len);
		*length = rx->len; //workaround
		//return -1;
	}

#ifdef DEBUG_1HZ_STAT
	bbd_update_stat(STAT_RX_SSI, *length);
#endif
//	pr_info("[SSPBBD]: %s -- (%d bytes)\n", __func__, *length);

	return 0;
}

void bcm_on_packet_recieved(void *_priv, unsigned char *data, unsigned int size)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)_priv;
	struct circ_buf *rd_circ = &priv->read_buf;
	size_t written = 0, avail = size;

	//pr_info("[SSPBBD]: %s ++\n", __func__);
	/* Copy into circ buffer */
	mutex_lock(&priv->rlock);
	do {
		size_t space_to_end = CIRC_SPACE_TO_END(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE);
		size_t copied = min(space_to_end, avail);

		memcpy((void *) rd_circ->buf + rd_circ->head, data + written, copied);
		avail -= copied;
		written += copied;
		rd_circ->head = (rd_circ->head + copied) & (BCM_SPI_READ_BUF_SIZE - 1);
	} while (avail > 0 && CIRC_SPACE(rd_circ->head, rd_circ->tail, BCM_SPI_READ_BUF_SIZE));

	mutex_unlock(&priv->rlock);
	wake_up(&priv->poll_wait);

	if (avail > 0)
		pr_err("[SSPBBD]: input overrun error by %zd bytes!\n", avail);

	//pr_info("[SSPBBD]: %s received -- (%d bytes)\n", __func__, size);
}

static void bcm_rxtx_work_func(struct work_struct *work)
{
#ifdef DEBUG_1HZ_STAT
	u64 ts_rx_start = 0;
	u64 ts_rx_end = 0;
#endif
	struct bcm_rxtx_work *bcm_work = (struct bcm_rxtx_work *)work;
	struct bcm_spi_priv *priv = bcm_work->priv;
	struct circ_buf *wr_circ = &priv->write_buf;

	if (!bcm4773_hello(priv)) {
		pr_err("[SSPBBD]: %s[%s] timeout!!\n", __func__,
			bcm_work->type == WORK_TYPE_RX ? "RX WORK" : "TX WORK");
		bcm4773_debug_info();
		bbd_mcu_reset();
		return;
	}

	do {
		/* Read first */
		if (gpiod_get_value(priv->host_req)) {
			size_t avail;
#ifdef DEBUG_1HZ_STAT
			struct timespec ts;

			if (stat1hz.ts_irq) {
				ts = ktime_to_timespec(ktime_get_boottime());
				ts_rx_start = ts.tv_sec * 1000000000ULL
							+ ts.tv_nsec;
			}
#endif
			/* Receive SSI frame */
			if (bcm_ssi_rx(priv, &avail))
				break;

#ifdef DEBUG_1HZ_STAT
			bbd_update_stat(STAT_RX_SSI, avail);
			if (ts_rx_start && !gpiod_get_value(priv->host_req)) {
				ts = ktime_to_timespec(ktime_get_boottime());
				ts_rx_end = ts.tv_sec * 1000000000ULL
							+ ts.tv_nsec;
			}
#endif
			/* Call BBD */
			bbd_parse_asic_data(priv->rx_buf->data, avail, NULL, priv);
		}

		/* Next, write */
		if (CIRC_CNT(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE)) {
			size_t written = 0, avail = 0;

			mutex_lock(&priv->wlock);
			avail = CIRC_CNT(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE);
			/* For big packet, we should align xfer size to DMA word size and burst size.
			 * That is, SSI payload + one byte command should be multiple of (DMA word size * burst size)
			 */
			if (avail + 1 > 256)
				//1 for "1 byte cmd"
				avail -= (avail % (CONFIG_SPI_DMA_BYTES_PER_WORD * WORD_BURST_SIZE)) + 1;

			/* Copy from wr_circ the data */
			do {
				size_t cnt_to_end = CIRC_CNT_TO_END(wr_circ->head, wr_circ->tail,
						BCM_SPI_WRITE_BUF_SIZE);
				size_t copied = min(cnt_to_end, avail);

//				pr_info("[SSPBBD]: %s writing ++ (%d bytes)\n", __func__, copied);

				memcpy(priv->tx_buf->data + written, wr_circ->buf + wr_circ->tail, copied);
				avail -= copied;
				written += copied;
				wr_circ->tail = (wr_circ->tail + copied) & (BCM_SPI_WRITE_BUF_SIZE-1);
//				pr_info("[SSPBBD]: %s writing --\n", __func__);
			} while (avail > 0);
			mutex_unlock(&priv->wlock);

			/* Transmit SSI frame */
			if (bcm_ssi_tx(priv, written))
				break;

			wake_up(&priv->poll_wait);
#ifdef DEBUG_1HZ_STAT
			bbd_update_stat(STAT_TX_SSI, written);
#endif
		}

	} while (gpiod_get_value(priv->host_req) || CIRC_CNT(wr_circ->head, wr_circ->tail, BCM_SPI_WRITE_BUF_SIZE));

	bcm4773_bye(priv);

	/* Enable irq */
	{
		unsigned long int flags;
		spin_lock_irqsave(&priv->irq_lock, flags);

		/* we dont' want to enable irq when going to suspending */
		if (!atomic_read(&priv->suspending))
			if (!atomic_xchg(&priv->irq_enabled, 1))
				enable_irq(priv->spi->irq);

		spin_unlock_irqrestore(&priv->irq_lock, flags);
	}

#ifdef DEBUG_1HZ_STAT
	if (stat1hz.ts_irq && ts_rx_start && ts_rx_end) {
		u64 lat = ts_rx_start - stat1hz.ts_irq;
		u64 dur = ts_rx_end - ts_rx_start;

		stat1hz.min_rx_lat = (lat < stat1hz.min_rx_lat) ?
					lat : stat1hz.min_rx_lat;
		stat1hz.max_rx_lat = (lat > stat1hz.max_rx_lat) ?
					lat : stat1hz.max_rx_lat;
		stat1hz.min_rx_dur = (dur < stat1hz.min_rx_dur) ?
					dur : stat1hz.min_rx_dur;
		stat1hz.max_rx_dur = (dur > stat1hz.max_rx_dur) ?
					dur : stat1hz.max_rx_dur;
		stat1hz.ts_irq = 0;
	}
#endif
}


//--------------------------------------------------------------
//
//			   IRQ Handler
//
//--------------------------------------------------------------
static irqreturn_t bcm_irq_handler(int irq, void *pdata)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *) pdata;

	if (!gpiod_get_value(priv->host_req))
		return IRQ_HANDLED;
#ifdef DEBUG_1HZ_STAT
	{
	struct timespec ts;

	ts = ktime_to_timespec(ktime_get_boottime());
	stat1hz.ts_irq = ts.tv_sec * 1000000000ULL + ts.tv_nsec;
	}
#endif
	/* Disable irq */
	spin_lock(&priv->irq_lock);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(priv->spi->irq);

	spin_unlock(&priv->irq_lock);

	/* we don't want to queue work in suspending and shutdown */
	if (!atomic_read(&priv->suspending))
		queue_work(priv->serial_wq, (struct work_struct *)&priv->rx_work);

	return IRQ_HANDLED;
}


//--------------------------------------------------------------
//
//			   SPI driver operations
//
//--------------------------------------------------------------
//static int bcm_spi_suspend(struct spi_device *spi, pm_message_t state)
static int bcm_spi_suspend(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)spi_get_drvdata(spi);
	unsigned long int flags;

	pr_info("[SSPBBD]: %s ++\n", __func__);

	atomic_set(&priv->suspending, 1);

	/* Disable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

	if (priv->serial_wq)
		flush_workqueue(priv->serial_wq);

	pr_info("[SSPBBD]: %s --\n", __func__);
	return 0;
}

//static int bcm_spi_resume(struct spi_device *spi)
static int bcm_spi_resume(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)spi_get_drvdata(spi);
	unsigned long int flags;

	atomic_set(&priv->suspending, 0);

	/* Enable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (!atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

	return 0;
}

static void bcm_spi_shutdown(struct spi_device *spi)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *) spi_get_drvdata(spi);
	unsigned long int flags;

	pr_info("[SSPBBD]: %s ++\n", __func__);

	atomic_set(&priv->suspending, 1);

	/* Disable irq */
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(spi->irq);

	spin_unlock_irqrestore(&priv->irq_lock, flags);

	pr_info("[SSPBBD]: %s **\n", __func__);

	flush_workqueue(priv->serial_wq);
	destroy_workqueue(priv->serial_wq);
	priv->serial_wq = NULL;

	pr_info("[SSPBBD]: %s --\n", __func__);
}

/* the chip's power lines for lhd (it writes 0/1 to power-cycle the chip before loading its patch) */
static ssize_t mcu_power_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(dev);

	if (priv->vdd_mcu)
		return sysfs_emit(buf, "%d\n", priv->vdd_mcu_on);
	return sysfs_emit(buf, "%d\n", priv->mcu_pwr ? gpiod_get_value_cansleep(priv->mcu_pwr) : -1);
}

static ssize_t mcu_power_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(dev);
	bool on;

	if (kstrtobool(buf, &on))
		return -EINVAL;
	if (priv->vdd_mcu) {
		/* the vendor driver: switch the supply, then give it 20 ms */
		if (on && !priv->vdd_mcu_on) {
			int ret = regulator_enable(priv->vdd_mcu);

			if (ret) {
				dev_err(dev, "cannot enable vdd-mcu: %d\n", ret);
				return ret;
			}
			priv->vdd_mcu_on = true;
		} else if (!on && priv->vdd_mcu_on) {
			regulator_disable(priv->vdd_mcu);
			priv->vdd_mcu_on = false;
		}
		msleep(20);
	} else if (priv->mcu_pwr) {
		gpiod_set_value_cansleep(priv->mcu_pwr, on);
		msleep(20);
	}
	pr_info("[SSPBBD] mcu_power %d\n", on);
	return len;
}

static ssize_t gps_pwr_en_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", priv->gps_pwr ? gpiod_get_value_cansleep(priv->gps_pwr) : -1);
}

static ssize_t gps_pwr_en_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	struct bcm_spi_priv *priv = dev_get_drvdata(dev);
	bool on;

	if (kstrtobool(buf, &on))
		return -EINVAL;
	if (priv->gps_pwr)
		gpiod_set_value_cansleep(priv->gps_pwr, on);
	pr_info("[SSPBBD] gps_pwr_en %d\n", on);
	return len;
}

static DEVICE_ATTR_RW(mcu_power);
static DEVICE_ATTR_RW(gps_pwr_en);

static struct attribute *bcm_spi_attrs[] = {
	&dev_attr_mcu_power.attr,
	&dev_attr_gps_pwr_en.attr,
	NULL
};
ATTRIBUTE_GROUPS(bcm_spi);

static int bcm_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct bcm_spi_priv *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->spi = spi;

	priv->host_req = devm_gpiod_get(dev, "host-req", GPIOD_IN);
	priv->mcu_req = devm_gpiod_get(dev, "mcu-req", GPIOD_OUT_LOW);
	priv->mcu_resp = devm_gpiod_get(dev, "mcu-resp", GPIOD_IN);
	if (IS_ERR(priv->host_req) || IS_ERR(priv->mcu_req) || IS_ERR(priv->mcu_resp))
		return dev_err_probe(dev, -EINVAL, "host-req / mcu-req / mcu-resp GPIOs missing\n");
	/*
	 * Off until lhd powers the chip up (as the vendor's sensorhub and gps drivers do). Boards with a
	 * vdd-mcu supply (rev 10) switch that and keep the ssp-pwr-en line high, as the vendor DT does.
	 */
	priv->vdd_mcu = devm_regulator_get_optional(dev, "vdd-mcu");
	if (IS_ERR(priv->vdd_mcu)) {
		if (PTR_ERR(priv->vdd_mcu) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		priv->vdd_mcu = NULL;
	}
	priv->mcu_pwr = devm_gpiod_get_optional(dev, "mcu-power", priv->vdd_mcu ? GPIOD_OUT_HIGH : GPIOD_OUT_LOW);
	priv->gps_pwr = devm_gpiod_get_optional(dev, "gps-power", GPIOD_OUT_LOW);
	if (IS_ERR(priv->mcu_pwr) || IS_ERR(priv->gps_pwr))
		return dev_err_probe(dev, -EINVAL, "bad power GPIOs\n");

	spi->irq = gpiod_to_irq(priv->host_req);
	if (spi->irq < 0)
		return dev_err_probe(dev, spi->irq, "no interrupt for host-req\n");

	priv->tx_buf = devm_kmalloc(dev, sizeof(struct bcm_ssi_tx_frame), GFP_KERNEL);
	priv->rx_buf = devm_kmalloc(dev, sizeof(struct bcm_ssi_rx_frame), GFP_KERNEL);
	if (!priv->tx_buf || !priv->rx_buf)
		return -ENOMEM;

	priv->serial_wq = alloc_workqueue("bcm4773_wq", WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!priv->serial_wq)
		return -ENOMEM;

	init_waitqueue_head(&priv->poll_wait);
	priv->read_buf.buf = priv->_read_buf;
	priv->write_buf.buf = priv->_write_buf;
	mutex_init(&priv->rlock);
	mutex_init(&priv->wlock);
	INIT_WORK((struct work_struct *)&priv->rx_work, bcm_rxtx_work_func);
	priv->rx_work.type = WORK_TYPE_RX;
	priv->rx_work.priv = priv;
	INIT_WORK((struct work_struct *)&priv->tx_work, bcm_rxtx_work_func);
	priv->tx_work.type = WORK_TYPE_TX;
	priv->tx_work.priv = priv;
	spin_lock_init(&priv->irq_lock);
	atomic_set(&priv->irq_enabled, 0);
	atomic_set(&priv->suspending, 0);
	priv->ws = wakeup_source_register(dev, "bcm_spi");
	spi_set_drvdata(spi, priv);
	g_bcm_gps = priv;

	ret = request_irq(spi->irq, bcm_irq_handler, IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN, "ttyBCM", priv);
	if (ret) {
		dev_err(dev, "cannot get IRQ %d: %d\n", spi->irq, ret);
		goto free_wq;
	}

	priv->misc.minor = MISC_DYNAMIC_MINOR;
	priv->misc.name = "ttyBCM";
	priv->misc.fops = &bcm_spi_fops;
	ret = misc_register(&priv->misc);
	if (ret) {
		dev_err(dev, "cannot register /dev/ttyBCM: %d\n", ret);
		goto free_irq;
	}

	ret = bbd_init(dev);
	if (ret) {
		dev_err(dev, "bbd devices failed: %d\n", ret);
		goto free_misc;
	}
	dev_info(dev, "BCM4774 location/sensor hub: /dev/ttyBCM, irq %d, mcu-resp %d, supply %s\n", spi->irq,
		 gpiod_get_value(priv->mcu_resp), priv->vdd_mcu ? "vdd-mcu" : "mcu-power GPIO");
	return 0;

free_misc:
	misc_deregister(&priv->misc);
free_irq:
	free_irq(spi->irq, priv);
free_wq:
	destroy_workqueue(priv->serial_wq);
	wakeup_source_unregister(priv->ws);
	g_bcm_gps = NULL;
	return ret;
}

static void bcm_spi_remove(struct spi_device *spi)
{
	struct bcm_spi_priv *priv = (struct bcm_spi_priv *)spi_get_drvdata(spi);
	unsigned long flags;

	atomic_set(&priv->suspending, 1);
	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(spi->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
	bbd_exit();
	misc_deregister(&priv->misc);
	free_irq(spi->irq, priv);
	flush_workqueue(priv->serial_wq);
	destroy_workqueue(priv->serial_wq);
	wakeup_source_unregister(priv->ws);
	if (priv->vdd_mcu_on)
		regulator_disable(priv->vdd_mcu);
	g_bcm_gps = NULL;
}

static void bcm4773_debug_info(void)
{
	int pin_ttyBCM, pin_MCU_REQ, pin_MCU_RESP;
	int irq_enabled;

	pin_ttyBCM = gpiod_get_value(g_bcm_gps->host_req);
	pin_MCU_REQ = gpiod_get_value(g_bcm_gps->mcu_req);
	pin_MCU_RESP = gpiod_get_value(g_bcm_gps->mcu_resp);

	irq_enabled = atomic_read(&g_bcm_gps->irq_enabled);

	pr_info("[SSPBBD]: %s pin_ttyBCM:%d, pin_MCU_REQ:%d, pin_MCU_RESP:%d\n",
			__func__, pin_ttyBCM, pin_MCU_REQ, pin_MCU_RESP);
	pr_info("[SSPBBD]: %s irq_enabled:%d\n", __func__, irq_enabled);
}


static const struct spi_device_id bcm_spi_id[] = {
	{ "bcm4774-ssp", 0 },
	{}
};
MODULE_DEVICE_TABLE(spi, bcm_spi_id);

static const struct of_device_id match_table[] = {
	{ .compatible = "brcm,bcm4774-ssp" },
	{},
};
MODULE_DEVICE_TABLE(of, match_table);

static DEFINE_SIMPLE_DEV_PM_OPS(bcm_spi_pm_ops, bcm_spi_suspend, bcm_spi_resume);


static struct spi_driver bcm_spi_driver = {
	.id_table = bcm_spi_id,
	.probe = bcm_spi_probe,
	.remove = bcm_spi_remove,
	.shutdown = bcm_spi_shutdown,
	.driver = {
		.name = "bcm4774-ssp",
		.pm = pm_sleep_ptr(&bcm_spi_pm_ops),
		.suppress_bind_attrs = true,
		.of_match_table = match_table,
		.dev_groups = bcm_spi_groups,
	},
};


//--------------------------------------------------------------
//
//			   Module init/exit
//
//--------------------------------------------------------------
static int __init bcm_spi_init(void)
{
	return spi_register_driver(&bcm_spi_driver);
}

static void __exit bcm_spi_exit(void)
{
	spi_unregister_driver(&bcm_spi_driver);
}

module_init(bcm_spi_init);
module_exit(bcm_spi_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Broadcom BCM4774 location/sensor hub: SPI/SSI transport and bridge (BBD) for lhd");
