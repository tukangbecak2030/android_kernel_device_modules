/*
 * Goodix Gesture Module
 *
 * Copyright (C) 2019 - 2020 Goodix, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be a reference
 * to you, when you are integrating the GOODiX's CTP IC into your system,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */
#include <linux/spinlock.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/input.h>
#include <linux/platform_device.h>
#include <linux/version.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/input/mt.h>
#include "goodix_ts_core.h"

#define TYPE_B_PROTOCOL

#define GOODIX_GESTURE_TYPE_LEN     32
#define GOODIX_GESTURE_DOUBLE_TAP   0xCC
#define GOODIX_GESTURE_SINGLE_TAP   0x4C
#define GOODIX_GESTURE_FOD_DOWN     0x46
#define GOODIX_GESTURE_FOD_UP       0x55
#define GOODIX_GESTURE_FOD_OFFSET   17

static bool module_initialized;
static bool gesture_irq_wake_enabled;

#define IRQ_EVENT_HEAD_LEN          8
#define FOD_EVENT_LEN               10
#define GOODIX_GESTURE_EVENT        0x20
#define IRQ_EVENT_HEAD_LEN_LARGER   32

static int gesture_event_handler(struct goodix_ts_core *cd,
			struct goodix_ts_event *ts_event, u8 *pre_buf)
{
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	struct goodix_ic_info_misc *misc = &cd->ic_info.misc;
	int ges_read_len;
	u8 event_status;
	int ret = 0;
	bool sync_late = false;

	ts_info("scptp_cur_state=%d\n", scp_tp_param.param0);

	if (scp_tp_param.param0 == 3) {
		ges_read_len = scp_tp_param.gesture_len;
		memcpy(pre_buf, scp_tp_param.gesture_data, ges_read_len);
	} else {
		ges_read_len = IRQ_EVENT_HEAD_LEN_LARGER;
		ret = hw_ops->read(cd, misc->touch_data_addr,
				pre_buf, ges_read_len);
	}

	if (debug_log_level >= GTP_LOG_DEBUG) {
		u8 dbg_buf[80] = {0};
		int dbg_ret = hw_ops->read(cd, 0x10218, dbg_buf, sizeof(dbg_buf));

		if (dbg_ret)
			ts_err("failed get debug info\n");
		else
			ts_debug("GF_DEBUG: %*ph\n", (int)sizeof(dbg_buf), dbg_buf);
	}

	if (ret) {
		ts_err("failed get gesture event head data");
		return ret;
	}

	if (debug_log_level >= GTP_LOG_DEBUG)
		ts_debug("len=%d, data_buf: %*ph\n",
				ges_read_len, ges_read_len, pre_buf);

	if (checksum_cmp(pre_buf, IRQ_EVENT_HEAD_LEN, CHECKSUM_MODE_U8_LE)) {
		ts_err("touch head checksum err");
		ts_err("touch_head %*ph", IRQ_EVENT_HEAD_LEN, pre_buf);
		if (pre_buf[4] == GOODIX_GESTURE_FOD_UP && pre_buf[0] == 0) {
			ts_info("warning: fod up checksum err");
			sync_late = true;
		} else {
			return -EINVAL;
		}
	}

	event_status = pre_buf[0];
	ts_info("touch_head %*ph", IRQ_EVENT_HEAD_LEN_LARGER, pre_buf);
	if (event_status & GOODIX_GESTURE_EVENT || sync_late) {
		ts_event->event_type = EVENT_GESTURE;
		ts_event->gesture_type = pre_buf[4];
	}

	if (cd->sync_mode == SYNC)
		hw_ops->after_event_handler(cd);
	return 0;
}

/**
 * goodix_gesture_ist - Gesture Irq handle
 * This functions is excuted when interrupt happended and
 * ic in doze mode.
 *
 * @cd: pointer to touch core data
 * @module: pointer to goodix_ext_module struct
 * return: 0 good execute, EVT_CANCEL_IRQEVT  stop execute
 */
int goodix_gesture_ist(struct goodix_ts_core *cd)
{
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	struct goodix_ts_event gs_event = {0};
	int ret;
	int key_value;
#ifdef TOUCH_FOD_SUPPORT
	unsigned int fodx, fody, fod_id;
	unsigned int overlay_area;
#endif
	u8 gesture_data[32] = {0};

	if (atomic_read(&cd->suspended) == 0)
		return EVT_CONTINUE;

	mutex_lock(&cd->report_mutex);

	ret = gesture_event_handler(cd, &gs_event, gesture_data);
	if (ret) {
		ts_err("failed get gesture data");
		goto re_send_ges_cmd;
	}

	if (!(gs_event.event_type & EVENT_GESTURE)) {
		ts_err("invalid event type: 0x%x", gs_event.event_type);
		goto re_send_ges_cmd;
	}

	fod_id = gesture_data[GOODIX_GESTURE_FOD_OFFSET];
	overlay_area = gesture_data[12];
	switch (gs_event.gesture_type) {

#ifdef TOUCH_FOD_SUPPORT
	case GOODIX_GESTURE_FOD_DOWN:
		if (!(cd->gesture_enabled & FOD_EN)) {
			ts_info("not enable FOD Down");
			if (cd->fod_finger)
				goto gesture_ist_exit;
			else
				break;
		}

		if (cd->fod_down_before_suspend) {
			ts_debug("fod down before suspend, no need report");
			goto gesture_ist_exit;
		}

		fodx = gesture_data[8] | (gesture_data[9] << 8);
		fody = gesture_data[10] | (gesture_data[11] << 8);
		fodx *= cd->board_data.super_resolution_factor;
		fody *= cd->board_data.super_resolution_factor;
		ts_debug("gesture coordinate fodx: %d, fody: %d, fod_id: %d, overlay_area: %d",
					fodx, fody, fod_id, overlay_area);
		input_report_key(cd->input_dev, BTN_INFO, 1);
		input_sync(cd->input_dev);
#ifdef TYPE_B_PROTOCOL
		input_mt_slot(cd->input_dev, fod_id);
		input_mt_report_slot_state(cd->input_dev, MT_TOOL_FINGER, 1);
#endif
		input_report_key(cd->input_dev, BTN_TOUCH, 1);
		input_report_key(cd->input_dev, BTN_TOOL_FINGER, 1);
		input_report_abs(cd->input_dev, ABS_MT_POSITION_X, fodx);
		input_report_abs(cd->input_dev, ABS_MT_POSITION_Y, fody);
		input_report_abs(cd->input_dev, ABS_MT_WIDTH_MAJOR, overlay_area);
		input_report_abs(cd->input_dev, ABS_MT_WIDTH_MINOR, overlay_area);
		input_sync(cd->input_dev);
		if (!cd->fod_finger)
			ts_info("gesture fod down, id %d, overlay_area: %d", fod_id, overlay_area);
		cd->fod_finger = true;
		update_fod_press_status_common(1);
		goto gesture_ist_exit;

	case GOODIX_GESTURE_FOD_UP:
		cd->fod_down_before_suspend = false;
		if (!(cd->gesture_enabled & FOD_EN) && (driver_get_touch_mode_common(TOUCH_ID, Touch_Nonui_Mode) != 2)) {
			ts_info("not enable FOD Up");
			if (cd->fod_finger)
				goto gesture_ist_exit;
			else
				break;
		}

		if (cd->fod_finger) {
			ts_info("gesture fod up, overlay_area: %d", overlay_area);
			cd->fod_finger = false;
			input_report_key(cd->input_dev, BTN_INFO, 0);
			input_sync(cd->input_dev);
#ifdef TYPE_B_PROTOCOL
			input_mt_slot(cd->input_dev, fod_id);
			input_mt_report_slot_state(cd->input_dev, MT_TOOL_FINGER, 0);
#endif
			input_report_key(cd->input_dev, BTN_TOUCH, 0);
			input_report_key(cd->input_dev, BTN_TOOL_FINGER, 0);
			input_sync(cd->input_dev);
			update_fod_press_status_common(0);
		}
		goto gesture_ist_exit;
#endif

	case GOODIX_GESTURE_SINGLE_TAP:
		if (!(cd->gesture_enabled & SINGLE_TAP_EN)) {
			ts_debug("not enable SINGLE-TAP");
			break;
		}
		ts_info("GTP gesture report single tap");
		key_value = KEY_GOTO;
		input_report_key(cd->input_dev, key_value, 1);
		input_sync(cd->input_dev);
		input_report_key(cd->input_dev, key_value, 0);
		input_sync(cd->input_dev);
		break;

	case GOODIX_GESTURE_DOUBLE_TAP:
		if (!(cd->gesture_enabled & DOUBLE_TAP_EN)) {
			ts_debug("not enable DOUBLE-TAP");
			break;
		}

		ts_info("GTP gesture report double tap");
		key_value = KEY_WAKEUP;
		input_report_key(cd->input_dev, key_value, 1);
		input_sync(cd->input_dev);
		input_report_key(cd->input_dev, key_value, 0);
		input_sync(cd->input_dev);
		break;
	default:
		ts_info("unsupported gesture: %x", gs_event.gesture_type);
		break;
	}

re_send_ges_cmd:
	if (scp_tp_param.param0 != 3) {
		if (hw_ops->gesture(cd, cd->gesture_enabled))
			ts_info("warning: failed re_send gesture cmd");
	}

gesture_ist_exit:
	mutex_unlock(&cd->report_mutex);

	return EVT_CANCEL_IRQEVT;
}

/**
 * gsx_gesture_before_suspend - execute gesture suspend routine
 * This functions is excuted to set ic into doze mode
 *
 * @cd: pointer to touch core data
 * @module: pointer to goodix_ext_module struct
 * return: 0 good execute, EVT_IRQCANCLED  stop execute
 */
int gsx_gesture_before_suspend(struct goodix_ts_core *cd)
{
	int ret;
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	ret = hw_ops->gesture(cd, cd->gesture_enabled);
	if (ret)
		ts_err("failed enter gesture mode");
	else
		ts_info("enter gesture mode");

	cd->work_status = TP_GESTURE;
	if (goodix_scp_tp_mistouch_close) {
		ts_info("enable AP gesture irq");
		hw_ops->irq_enable(cd, true);
		if (!gesture_irq_wake_enabled && !enable_irq_wake(cd->irq))
			gesture_irq_wake_enabled = true;
	}

	return EVT_CANCEL_SUSPEND;
}

int gsx_gesture_before_resume(struct goodix_ts_core *cd)
{
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	hw_ops->irq_enable(cd, false);
	if (gesture_irq_wake_enabled) {
		disable_irq_wake(cd->irq);
		gesture_irq_wake_enabled = false;
	}
	hw_ops->resume(cd);

	//if (cd->low_attn_status) {
	//	cd->hw_ops->fod_attn(cd, 3);
	//	ts_info("set low forever attn after reset");
	//} else {
	//	if (cd->thp_fod_status == 0 && cd->fod_finger== 0) {
	//		cd->hw_ops->fod_attn(cd, 5);
	//		ts_info("set low attn after reset");
	//	} else {
	//		cd->hw_ops->fod_attn(cd, 4);
	//		ts_info("set high attn after reset");
	//	}
	//}

	return EVT_CANCEL_RESUME;
}

int gesture_module_init(void)
{
	module_initialized = true;
	ts_info("gesture module init success");

	return 0;
}

void gesture_module_exit(void)
{
	ts_info("gesture module exit");
	if (!module_initialized)
		return;

	gesture_irq_wake_enabled = false;
	module_initialized = false;
}
