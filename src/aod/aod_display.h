/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * /dev/aod_display: aod_emu's interface for the display composer (dream2lte).
 *
 * While aod_service shows the always-on screen, aod_emu wakes the phone at every minute boundary (RTC alarm) and
 * makes /dev/aod_display readable (POLLIN). The composer then asks for the time and layout (AOD_DISP_INFO) and the
 * bitmaps (AOD_DISP_GET_FB), redraws the clock digits over the frame HarmonyOS left on the panel, shows it and
 * calls AOD_DISP_DONE so the phone may sleep again (aod_emu lets it sleep after AOD_DISP_TIMEOUT_MS anyway).
 */
#ifndef AOD_DISPLAY_H
#define AOD_DISPLAY_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define AOD_DISP_MAGIC 0xb3
#define AOD_DISP_SLOTS 4
#define AOD_DISP_TIMEOUT_MS 3000

/* bitmaps aod_service hands over, by their position in SetDynamicFB */
enum aod_disp_fb {
	AOD_FB_CLOCK = 0,	/* clock area as drawn at screen off (digits, date, battery) */
	AOD_FB_FONT = 1,	/* digits 0..9 stacked vertically, digit_w x digit_h each */
	AOD_FB_WALLPAPER = 2,	/* full screen background */
};

struct aod_disp_info {
	__u32 seq;		/* minute ticks since load: changes when POLLIN fires */
	__u32 active;		/* aod_service has the always-on screen up */
	__u32 hour;		/* local time, 0..23 (or 1..12 in 12 hour format) */
	__u32 minute;
	__u32 format_12h;
	__u32 screen_w, screen_h;	/* full screen item (1440 x 2960) */
	__s32 clock_x, clock_y;	/* clock area on the screen (item 0 of SetTimeRect) */
	__u32 clock_w, clock_h;
	__s32 slot_x[AOD_DISP_SLOTS];	/* digit slots on the screen: hour tens, hour units, minute tens, units */
	__s32 slot_y[AOD_DISP_SLOTS];
	__u32 digit_w, digit_h;
	__u32 fb_len[3];	/* bytes of AOD_FB_CLOCK / FONT / WALLPAPER, 0 if missing */
	__u32 reserved[8];
};

struct aod_disp_fb_req {
	__u32 index;		/* enum aod_disp_fb */
	__s32 fd;		/* out: a new dma-buf fd (read only, close-on-exec) */
	__u32 len;		/* out: bytes of pixels (4 per pixel, RGBA premultiplied) */
	__u32 reserved;
};

#define AOD_DISP_INFO _IOR(AOD_DISP_MAGIC, 1, struct aod_disp_info)
#define AOD_DISP_GET_FB _IOWR(AOD_DISP_MAGIC, 2, struct aod_disp_fb_req)
#define AOD_DISP_DONE _IO(AOD_DISP_MAGIC, 3)

#endif
