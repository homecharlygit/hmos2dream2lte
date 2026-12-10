/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright 2015 Broadcom Corporation
 * The BBD (Broadcom Bridge Driver), ported to Linux 7.3 for the Galaxy S8+ (hmos2dream2lte).
 */
#ifndef __BBD_H__
#define __BBD_H__

#include <linux/types.h>

struct device;

enum {
	BBD_MINOR_SHMD = 0,
	BBD_MINOR_SENSOR = 1,
	BBD_MINOR_CONTROL = 2,
	BBD_MINOR_PATCH = 3,
	BBD_DEVICE_INDEX
};

#define BBD_MAX_DATA_SIZE	4096

#define BBD_CTRL_RESET_REQ	"BBD:RESET_REQ"
#define ESW_CTRL_READY		"ESW:READY"
#define ESW_CTRL_NOTREADY	"ESW:NOTREADY"
#define ESW_CTRL_CRASHED	"ESW:CRASHED"
#define BBD_CTRL_DEBUG_ON	"BBD:DEBUG=1"
#define BBD_CTRL_DEBUG_OFF	"BBD:DEBUG=0"
#define BBD_CTRL_PASSTHRU_ON	"BBD:PassThru=1"
#define BBD_CTRL_PASSTHRU_OFF	"BBD:PassThru=0"
#define SSP_DEBUG_ON		"SSP:DEBUG=1"
#define SSP_DEBUG_OFF		"SSP:DEBUG=0"
#define SSI_DEBUG_ON		"SSI:DEBUG=1"
#define SSI_DEBUG_OFF		"SSI:DEBUG=0"
#define BBD_CTRL_SSI_PATCH_BEGIN "SSI:PassThru=1"
#define BBD_CTRL_SSI_PATCH_END	"SSI:PassThru=0"
#define GPSD_SENSOR_ON		"GPSD:SENSOR_ON"
#define GPSD_SENSOR_OFF		"GPSD:SENSOR_OFF"
#define BBD_CTRL_GPS_ON		"GPSD:CORE_ON"
#define BBD_CTRL_GPS_OFF	"GPSD:CORE_OFF"
#define BBD_CTRL_LHD_STOP	"LHD:STOP"

/* callbacks for packets from the chip to a sensor hub driver in the kernel (none here: userspace uses /dev/bbd_shmd) */
typedef struct {
	int (*on_packet)(void *ssh_data, const char *buf, size_t size);
	int (*on_packet_alarm)(void *ssh_data);
	int (*on_control)(void *ssh_data, const char *str_ctrl);
	int (*on_mcu_ready)(void *ssh_data, bool ready);
	int (*on_mcu_reset)(void *ssh_data);
} bbd_callbacks;

void bbd_register(void *ext_data, bbd_callbacks *pcallbacks);
ssize_t bbd_send_packet(unsigned char *buf, size_t size);
int bbd_mcu_reset(void);
int bbd_init(struct device *dev);
void bbd_exit(void);
ssize_t bbd_on_read(unsigned int minor, const unsigned char *buf, size_t size);
ssize_t bbd_sensor_write(const unsigned char *buf, size_t size);
ssize_t bbd_control(const char *buf, ssize_t len);
void bbd_log_hex(const char *intro, const unsigned char *data, unsigned long len);

/* bcm_gps_spi.c / bbd_rpc_lh.c */
void bcm_on_packet_recieved(void *priv, unsigned char *data, unsigned int size);
void bbd_parse_asic_data(unsigned char *data, unsigned short len,
			 void (*to_gpsd)(unsigned char *packet, unsigned short len, void *priv), void *priv);

#endif /* __BBD_H__ */
