/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 The LineageOS Project
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 *
 * Xiaomi mi_display kernel interface header for Redwood (POCO X5 Pro 5G)
 * Reverse-engineered from stock HyperOS vendor binaries:
 *   - libsdmcore.so
 *   - lights.qcom.so
 *   - vendor.xiaomi.hardware.displayfeature@1.0-service
 *   - displayfeature.default.so
 *   - vendor.qti.hardware.display.composer-service
 *   - msm_drm.ko (stock kernel 5.4 mi_disp implementation)
 */

#ifndef _MI_DISP_H_
#define _MI_DISP_H_

#include <linux/types.h>
#include <linux/ioctl.h>

#define MI_DISP_CLASS_NAME       "mi_display"
#define MI_DISP_DEVICE_NAME      "disp_feature"
#define MI_DISP_DSI0_DEV_NAME    "disp-DSI-0"
#define MI_DISP_DSI1_DEV_NAME    "disp-DSI-1"

#define MI_DISP_PRIMARY          0
#define MI_DISP_SECONDARY        1

/*
 * Display Feature Identifiers
 * Used in struct disp_feature_req.feature_id
 */
enum mi_disp_feature_id {
	DISP_FEATURE_COLOR_MODE        = 0,
	DISP_FEATURE_EYECARE           = 1,
	DISP_FEATURE_PANEL_MODE        = 2, /* Flat mode */
	DISP_FEATURE_DOZE_BRIGHTNESS   = 3,
	DISP_FEATURE_SUNLIGHT          = 4,
	DISP_FEATURE_NIGHT             = 5,
	DISP_FEATURE_COLOR_TEMP        = 6,
	DISP_FEATURE_EXPERT_MODE       = 7,
	DISP_FEATURE_DC_DIMMING        = 8,
	DISP_FEATURE_HBM               = 9,
	DISP_FEATURE_PAPER_MODE        = 10,
	DISP_FEATURE_TRUE_TONE         = 11,
	DISP_FEATURE_CABC              = 12,
	DISP_FEATURE_DFPS              = 13,
	DISP_FEATURE_LOCAL_HBM         = 14,
	DISP_FEATURE_HDR               = 15,
	DISP_FEATURE_MAX               = 32,
};

#define DISP_FEATURE_DC DISP_FEATURE_DC_DIMMING

/*
 * Display Event Identifiers
 * Used in struct disp_event_req and struct disp_event / disp_event_resp.
 * Matches HyperOS libmisurfaceflinger (FodMonitorThread::readyToRun/threadLoop).
 */
enum mi_disp_event_type {
	MI_DISP_EVENT_POWER            = 0,
	MI_DISP_EVENT_BACKLIGHT        = 1,
	MI_DISP_EVENT_FOD              = 2, /* Fingerprint on Display */
	MI_DISP_EVENT_DOZE             = 3,
	MI_DISP_EVENT_HBM              = 4,
	MI_DISP_EVENT_BRIGHTNESS_CLONE = 5,
	MI_DISP_EVENT_DC               = 6,
	MI_DISP_EVENT_CABC             = 7,
	MI_DISP_EVENT_FPS              = 8,
	MI_DISP_EVENT_MAX              = 13,
};

#define MI_DISP_EVENT_BRIGHTNESS MI_DISP_EVENT_BRIGHTNESS_CLONE

/*
 * Base request header common to all disp ioctl requests
 */
struct disp_base {
	__u32 flag;
	__u32 disp_id;
};

/*
 * [0] MI_DISP_IOCTL_VERSION - 0x800c4400 (12 bytes)
 */
struct disp_version_info {
	struct disp_base base;
	__u32 version;
};

/*
 * [1] MI_DISP_IOCTL_SET_FEATURE - 0xc0304401 (48 bytes)
 * [15] MI_DISP_IOCTL_GET_FEATURE - 0xc030440f (48 bytes)
 */
struct disp_feature_req {
	struct disp_base base;
	__u32 feature_id;
	__u32 value;
	__u32 tx_len;
	__u32 reserved1;
	__u64 tx_ptr;
	__u32 rx_len;
	__u32 reserved2;
	__u64 rx_ptr;
};

/*
 * [2] MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS - 0x400c4402 (12 bytes)
 * [3] MI_DISP_IOCTL_GET_DOZE_BRIGHTNESS - 0x800c4403 (12 bytes)
 */
struct disp_doze_brightness_req {
	struct disp_base base;
	__u32 doze_brightness;
};

/*
 * [4] MI_DISP_IOCTL_GET_PANEL_INFO - 0xc0184404 (24 bytes)
 */
struct disp_panel_info {
	struct disp_base base;
	__u32 len;
	__u32 reserved;
	__u64 data_ptr;
};

/*
 * [5] MI_DISP_IOCTL_GET_WP_INFO - 0xc0184405 (24 bytes)
 */
struct disp_wp_info {
	struct disp_base base;
	__u32 len;
	__u32 reserved;
	__u64 data_ptr;
};

/*
 * [6] MI_DISP_IOCTL_GET_FPS - 0x800c4406 (12 bytes)
 */
struct disp_fps_info {
	struct disp_base base;
	__u32 fps;
};

/*
 * [7] MI_DISP_IOCTL_REGISTER_EVENT   - 0x400c4407 (12 bytes)
 * [8] MI_DISP_IOCTL_DEREGISTER_EVENT - 0x400c4408 (12 bytes)
 */
struct disp_event_req {
	struct disp_base base;
	__u32 type;
};

/*
 * [9]  MI_DISP_IOCTL_WRITE_DSI_CMD - 0x40284409 (40 bytes)
 * [10] MI_DISP_IOCTL_READ_DSI_CMD  - 0xc028440a (40 bytes)
 */
struct disp_dsi_cmd_req {
	struct disp_base base;
	__u32 opcode;
	__u32 tx_len;
	__u64 tx_ptr;
	__u32 rx_len;
	__u64 rx_ptr;
};

/*
 * [11] MI_DISP_IOCTL_GET_BRIGHTNESS - 0x8010440b (16 bytes)
 */
struct disp_brightness_info {
	struct disp_base base;
	__u32 brightness;
	__u32 max_brightness;
};

/*
 * [14] MI_DISP_IOCTL_SET_LOCAL_HBM - 0x400c440e (12 bytes)
 */
struct disp_local_hbm_req {
	struct disp_base base;
	__u32 local_hbm_val;
};

/*
 * Event header/response structure returned by read() on /dev/mi_display/disp_feature.
 * Userspace FodMonitorThread expects a 12-byte header (disp_id, type, length) where
 * length equals total record size (12 + payload_len = 16 for 4-byte events).
 */
struct disp_event {
	__s32 disp_id;
	__u32 type;
	__u32 length;
};

struct disp_event_resp {
	struct disp_event base;
	__u8 data[];
};

/*
 * IOCTL Definition Macros (Magic 'D' = 0x44)
 */
#define MI_DISP_IOCTL_MAGIC 'D'

#define MI_DISP_IOCTL_VERSION \
	_IOR(MI_DISP_IOCTL_MAGIC, 0, struct disp_version_info)
#define MI_DISP_IOCTL_SET_FEATURE \
	_IOWR(MI_DISP_IOCTL_MAGIC, 1, struct disp_feature_req)
#define MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS \
	_IOW(MI_DISP_IOCTL_MAGIC, 2, struct disp_doze_brightness_req)
#define MI_DISP_IOCTL_GET_DOZE_BRIGHTNESS \
	_IOR(MI_DISP_IOCTL_MAGIC, 3, struct disp_doze_brightness_req)
#define MI_DISP_IOCTL_GET_PANEL_INFO \
	_IOWR(MI_DISP_IOCTL_MAGIC, 4, struct disp_panel_info)
#define MI_DISP_IOCTL_GET_WP_INFO \
	_IOWR(MI_DISP_IOCTL_MAGIC, 5, struct disp_wp_info)
#define MI_DISP_IOCTL_GET_FPS \
	_IOR(MI_DISP_IOCTL_MAGIC, 6, struct disp_fps_info)
#define MI_DISP_IOCTL_REGISTER_EVENT \
	_IOW(MI_DISP_IOCTL_MAGIC, 7, struct disp_event_req)
#define MI_DISP_IOCTL_DEREGISTER_EVENT \
	_IOW(MI_DISP_IOCTL_MAGIC, 8, struct disp_event_req)
#define MI_DISP_IOCTL_WRITE_DSI_CMD \
	_IOW(MI_DISP_IOCTL_MAGIC, 9, struct disp_dsi_cmd_req)
#define MI_DISP_IOCTL_READ_DSI_CMD \
	_IOWR(MI_DISP_IOCTL_MAGIC, 10, struct disp_dsi_cmd_req)
#define MI_DISP_IOCTL_GET_BRIGHTNESS \
	_IOR(MI_DISP_IOCTL_MAGIC, 11, struct disp_brightness_info)
#define MI_DISP_IOCTL_SET_LOCAL_HBM \
	_IOW(MI_DISP_IOCTL_MAGIC, 14, struct disp_local_hbm_req)
#define MI_DISP_IOCTL_GET_FEATURE \
	_IOWR(MI_DISP_IOCTL_MAGIC, 15, struct disp_feature_req)

/* From msm_drm: scale of the panel size reported to userspace */
void dsi_display_set_mm_scale(unsigned int scale);

#endif /* _MI_DISP_H_ */
