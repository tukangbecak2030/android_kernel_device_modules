// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/notifier.h>
#include <linux/interrupt.h>
#include <linux/pinctrl/consumer.h>
#include <linux/soc/mediatek/mtk_tinysys_ipi.h>

#include "focaltech_core.h"
#include <scp_rv.h>   /* scp_ipidev/scp_A_*_notify/scp_get_reserve_mem_*/
static void fts_scp_tp_gesture_process_work_fun(struct work_struct *work);
static void fts_scp_tp_sendparam_work_fun(struct work_struct *work);
static int fts_scp_tp_ipi_handler(unsigned int ipi_id, void *prdata, void *data, unsigned int len);
void focal_scp_gesture(void);
int focal_select_touchmode(u32 mode);

#define debug_log_level fts_debug_log_level

#include "focaltech_test/focaltech_test.h"

#ifndef IPI_OUT_SCP_TP
#define IPI_OUT_SCP_TP		54
#endif
#ifndef IPI_IN_SCP_TP
#define IPI_IN_SCP_TP		55
#endif
/* scp_rv.h: enum SCP_NOTIFY_EVENT { SCP_EVENT_READY = 0, SCP_EVENT_STOP, ... } */
#ifndef SCP_EVENT_READY
#define SCP_EVENT_READY		0
#define SCP_EVENT_STOP		1
#endif
#ifndef SCP_THP_MEM_ID
#define SCP_THP_MEM_ID		22
#endif

struct scp_tp_params fts_scp_tp_param;
bool fts_scp_tp_mistouch_close;
bool fts_wait_scp_ack;
u64 fts_ddr_phys_addr;
u64 fts_ddr_virt_addr;
u64 fts_ddr_phys_addr_size;

static wait_queue_head_t fts_ap_wait_queue;
struct work_struct fts_scp_tp_gesture_process_work;
struct delayed_work fts_scp_tp_sendparam_work;
static u32 fts_notify_payload[3];
static int fts_scp_tp_scp_ready_notifier_call(struct notifier_block *nb,
					      unsigned long action, void *v);
static struct notifier_block fts_scp_tp_scp_ready_notifier = {
	.notifier_call = fts_scp_tp_scp_ready_notifier_call,
};

void fts_scp_tp_get_reserve_mem(void)
{
	fts_ddr_phys_addr = scp_get_reserve_mem_phys(SCP_THP_MEM_ID);
	fts_ddr_virt_addr = scp_get_reserve_mem_virt(SCP_THP_MEM_ID);
	fts_ddr_phys_addr_size = scp_get_reserve_mem_size(SCP_THP_MEM_ID);

	if (debug_log_level >= 3)
		FTS_INFO("ddr_phys_addr=%llx,ddr_virt_addr=%llx,ddr_phys_addr_size=%llu",
			 fts_ddr_phys_addr, fts_ddr_virt_addr, fts_ddr_phys_addr_size);

	if (!fts_ddr_phys_addr_size || !fts_ddr_virt_addr || !fts_ddr_phys_addr) {
		if (debug_log_level)
			FTS_ERROR("scp_tp_get_reserve_mem fail");
	}
}

int fts_scp_tp_ipi_send(u32 arg0, u32 arg1, u32 arg2, u32 arg3)
{
	u32 arg[4];
	int ret;

	arg[0] = arg0;
	arg[1] = arg1;
	arg[2] = arg2;
	arg[3] = arg3;

	ret = mtk_ipi_send(&scp_ipidev, IPI_OUT_SCP_TP, 0, arg, sizeof(arg) / 4, 80);
	if (ret) {
		if (debug_log_level)
			FTS_ERROR("scp_tp_ipi_send error, ret = %d", ret);
	}
	return ret;
}

int fts_scp_tp_sendparam(void)
{
	if (!fts_ddr_phys_addr) {
		if (debug_log_level)
			FTS_ERROR("ddr_phys_addr is null");
		return 1;
	}

	if (debug_log_level >= 3) {
		FTS_INFO("ddr_virt_addr=0x%llx, ddr_phys_addr=0x%llx, ddr_phys_addr_size=%llx, sizeof(struct scp_tp_params)=%lu",
			 fts_ddr_virt_addr, fts_ddr_phys_addr, fts_ddr_phys_addr_size,
			 sizeof(struct scp_tp_params));
		FTS_INFO("scp_tp_param: 0x%x, %d\n",
			 fts_scp_tp_param.field_08, fts_scp_tp_param.field_10);
	}

	memcpy((void *)fts_ddr_virt_addr, &fts_scp_tp_param,
	       sizeof(fts_scp_tp_param));

	return fts_scp_tp_ipi_send(1, (u32)fts_ddr_phys_addr,
				   (u32)fts_ddr_phys_addr_size, 0);
}

int fts_scp_tp_init(void)
{
	int ret;

	if (debug_log_level >= 3)
		FTS_INFO("scp_tp_init in probe");

	init_waitqueue_head(&fts_ap_wait_queue);
	INIT_WORK(&fts_scp_tp_gesture_process_work,
		  fts_scp_tp_gesture_process_work_fun);
	INIT_DELAYED_WORK(&fts_scp_tp_sendparam_work,
			  fts_scp_tp_sendparam_work_fun);

	ret = mtk_ipi_register(&scp_ipidev, IPI_IN_SCP_TP, fts_scp_tp_ipi_handler,
			       NULL, fts_notify_payload);
	if (ret) {
		if (debug_log_level)
			FTS_ERROR("touch_ipi_register error, ret = %d", ret);
	} else {
		fts_scp_tp_get_reserve_mem();
		scp_A_register_notify(&fts_scp_tp_scp_ready_notifier);
	}
	return ret;
}

void fts_scp_tp_exit(void)
{
	if (debug_log_level >= 3)
		FTS_INFO("scp_tp_exit in");

	scp_A_unregister_notify(&fts_scp_tp_scp_ready_notifier);
}

static void fts_scp_tp_gesture_process_work_fun(struct work_struct *work)
{
	if (debug_log_level >= 3)
		FTS_INFO("gesture len=%d, type=%d, data_buf: %*ph\n",
			 fts_scp_tp_param.gesture_len,
			 fts_scp_tp_param.gesture_type,
			 fts_scp_tp_param.gesture_len,
			 fts_scp_tp_param.gesture_data);

	focal_scp_gesture();
}

static void fts_scp_tp_sendparam_work_fun(struct work_struct *work)
{
	static int retrycount;

	if (debug_log_level >= 3)
		FTS_INFO("scp_tp_sendparam_work_fun enter");

	fts_scp_tp_sendparam();
	usleep_range(15000, 16000);

	if (fts_scp_tp_param.param0 == 1 && retrycount <= 4) {
		retrycount++;
		if (debug_log_level >= 3)
			FTS_INFO("scp_tp_sendparam_work_fun retry %d", retrycount);
		schedule_delayed_work(&fts_scp_tp_sendparam_work,
				      msecs_to_jiffies(1000));
	}
}

static int fts_scp_tp_ipi_handler(unsigned int ipi_id, void *prdata, void *data,
				  unsigned int len)
{
	u32 *msg = data;

	if (debug_log_level >= 3)
		FTS_INFO("[scp-tp]: working status:%d, event:%d",
			 fts_scp_tp_param.param0, msg[0]);

	switch (msg[0]) {
	case 0x11:
	case 0x12:
	case 0x14:
		fts_scp_tp_param.gesture_type = *(u32 *)(fts_ddr_virt_addr + 0x28);
		fts_scp_tp_param.gesture_len = *(u32 *)(fts_ddr_virt_addr + 0x2c);
		memcpy(fts_scp_tp_param.gesture_data,
		       (void *)(fts_ddr_virt_addr + 0x30),
		       fts_scp_tp_param.gesture_len);
		queue_work(system_percpu_wq, &fts_scp_tp_gesture_process_work);
		break;

	case 0x13:	/* CMD_SCP2AP_GETPARAM */
		if (debug_log_level >= 3)
			FTS_INFO("get CMD_SCP2AP_GETPARAM\n");
		fts_scp_tp_param.param0 = 2;
		break;

	case 0x15:	/* ack */
		fts_wait_scp_ack = true;
		wake_up(&fts_ap_wait_queue);
		break;

	case 0x16:	/* CMD_SCP2AP_REQPARAM */
		if (debug_log_level >= 3)
			FTS_INFO("get CMD_SCP2AP_REQPARAM, cur_state=%d\n",
				 fts_scp_tp_param.param0);
		if (fts_scp_tp_param.param0 == 1 || fts_scp_tp_param.param0 == 2)
			break;
		if (debug_log_level >= 3)
			FTS_INFO("send param in CMD_SCP2AP_REQPARAM");
		fts_scp_tp_param.param0 = 1;
		schedule_delayed_work(&fts_scp_tp_sendparam_work, 0);
		break;

	case 0xf1:	/* CMD_SCP2AP_TEST0 */
		if (debug_log_level >= 3)
			FTS_INFO("get CMD_SCP2AP_TEST0\n");
		break;

	default:
		if (debug_log_level >= 3)
			FTS_INFO("unknow event from SCP: %*ph\n", len, data);
		break;
	}
	return 0;
}

int fts_scp_tp_switch(u32 mode)
{
	u32 gesture_type = 0;
	int ret = 0;

	if (driver_get_touch_mode_common(TOUCH_ID, DATA_MODE_11))
		gesture_type |= 0x01;
	if (driver_get_touch_mode_common(TOUCH_ID, DATA_MODE_14))
		gesture_type |= 0x02;
	if (driver_get_touch_mode_common(TOUCH_ID, DATA_MODE_10)) {
		gesture_type |= 0x04;
		if (driver_get_touch_mode_common(TOUCH_ID, DATA_MODE_16))
			gesture_type |= 0x01;
	}

	if (debug_log_level >= 3)
		FTS_INFO("[scp-tp]: switch to %d, gesture=0x%x",
			 mode & 0x1, gesture_type);

	if (mode & 0x1) {
		if (fts_scp_tp_param.param0 > 1) {
			fts_scp_tp_param.param0 = 3;
			ret = focal_select_touchmode(mode & 0x1);
			if (ret < 0)
				goto pin_fail;
			goto to_scp;
		}
		goto not_ready;
	}

	fts_scp_tp_ipi_send(2, 0, gesture_type, 0);

	if (fts_wait_scp_ack) {
		if (debug_log_level >= 3)
			FTS_INFO("wait scp ack back, switch to ap");
	} else {
		if (wait_event_interruptible_timeout(fts_ap_wait_queue,
						     fts_wait_scp_ack,
						     msecs_to_jiffies(50)) <= 0) {
			if (debug_log_level)
				FTS_ERROR("scp_tp_ipi_send error, switch to ap");
		} else {
			if (debug_log_level >= 3)
				FTS_INFO("wait scp ack back, switch to ap");
		}
	}

	fts_wait_scp_ack = false;
	if (fts_scp_tp_param.param0 > 1) {
		fts_scp_tp_param.param0 = 4;
		ret = focal_select_touchmode(0);
		if (ret < 0)
			goto pin_fail;
		return ret;
	}

not_ready:
	if (debug_log_level)
		FTS_ERROR("scp not ready, don't change state");
	ret = focal_select_touchmode(mode & 0x1);
	if (ret < 0)
		goto pin_fail;
	if (!(mode & 0x1))
		return ret;

to_scp:
	return fts_scp_tp_ipi_send(2, 1, gesture_type, 0);

pin_fail:
	if (debug_log_level)
		FTS_ERROR("Failed to select default pinstate, ret:%d", ret);
	return ret;
}

static int fts_scp_tp_scp_ready_notifier_call(struct notifier_block *nb,
					      unsigned long action, void *v)
{
	if (action == SCP_EVENT_READY) {
		fts_scp_tp_mistouch_close = 0;
		if (fts_scp_tp_param.param0 != 1) {
			if (debug_log_level >= 3)
				FTS_INFO("send param in SCP_EVENT_READY");
			fts_scp_tp_param.param0 = 1;
			schedule_delayed_work(&fts_scp_tp_sendparam_work, 0);
		}
		if (debug_log_level >= 3)
			FTS_INFO("get SCP_EVENT_READY");
		return 0;
	}

	if (action == SCP_EVENT_STOP) {
		fts_scp_tp_mistouch_close = 1;
		cancel_delayed_work(&fts_scp_tp_sendparam_work);
		if (fts_scp_tp_param.param0 == 3) {
			if (debug_log_level >= 3)
				FTS_INFO("switch to ap in SCP_EVENT_STOP");
			focal_select_touchmode(0);
		}
		if (debug_log_level >= 3)
			FTS_INFO("get SCP_EVENT_STOP");
		return 0;
	}
	return 0;
}

int focal_select_touchmode(u32 mode)
{
	struct fts_ts_data *ts_data = fts_data;

	if (mode & 0x1) {
		fts_irq_disable();
		if (irq_set_irq_wake(ts_data->irq, 0))
			if (debug_log_level >= 4)
				FTS_DEBUG("disable_irq_wake(irq:%d) fail",
					  ts_data->irq);
		return pinctrl_select_state(ts_data->pinctrl,
					   ts_data->pinctrl_touch_mode_scp);
	} else {
		fts_irq_enable();
		if (irq_set_irq_wake(ts_data->irq, 1))
			if (debug_log_level >= 4)
				FTS_DEBUG("enable_irq_wake(irq:%d) fail",
					  ts_data->irq);
		return pinctrl_select_state(ts_data->pinctrl,
					   ts_data->pinctrl_touch_mode_ap);
	}
}

extern int fts_read_and_report_foddata(struct fts_ts_data *data);

void focal_scp_gesture(void)
{
	struct fts_ts_data *ts_data = fts_data;

	pm_stay_awake(ts_data->dev);

	if (fts_read_and_report_foddata(ts_data))
		FTS_ERROR("fail to get fod data in scp handler");

	if (fts_gesture_readdata(ts_data, NULL))
		FTS_ERROR("fail to get gesture data in scp handler");

	pm_relax(ts_data->dev);
}

bool ic_self_test_flag;

u8 focal_get_ic_self_test_mode(void)
{
	if (debug_log_level >= 4)
		FTS_DEBUG("enter ic_self_test_flag %d", ic_self_test_flag);

	return ic_self_test_flag;
}

int fts_gesture_10diff_reg_write(u8 value)
{
	u8 read_buf = 0;
	int i;

	for (i = 0; i < 5; i++) {
		fts_write_reg(FACTROY_REG_CB_BUF_SEL, value);
		msleep(1);
		fts_read_reg(FACTROY_REG_CB_BUF_SEL, &read_buf);
		if (read_buf == value)
			break;
	}

	if (read_buf == value) {
		if (debug_log_level >= 3)
			FTS_INFO("[GESTURE]sucessed send gesture_10diff cmd!\n");
		return 0;
	}
	if (debug_log_level)
		FTS_ERROR("[GESTURE CMD ERROR]failed send gesture_10diff cmd!\n");
	return -EIO;
}

int fts_htc_set_double_scan(u8 value)
{
	u8 buf[2];
	int ret;

	buf[0] = 0x9D;
	buf[1] = value;

	ret = fts_write(buf, sizeof(buf));
	if (ret < 0) {
		if (debug_log_level)
			FTS_ERROR("data write(addr:%x) fail,value:%x,ret:%d",
				  buf[0], buf[1], ret);
	}
	return ret;
}

int fts_charger_on(struct fts_ts_data *ts_data, bool on)
{
	int ret;

	if (!ts_data || IS_ERR(ts_data))
		return -EINVAL;

	if (debug_log_level >= 3)
		FTS_INFO("charger usb %s", (on & 0x1) ? "in" : "out");

	ret = fts_write_reg(FTS_REG_CHARGER_MODE_EN, on & 0x1);
	if (ret < 0) {
		if (debug_log_level)
			FTS_ERROR("failed to set power supply status:%d",
				  fts_data->charger_status);
	} else {
		if (debug_log_level >= 4)
			FTS_DEBUG("success to set power supply status:%d",
				  fts_data->charger_status);
	}
	return ret;
}

int fts_palm_on(struct fts_ts_data *ts_data, bool on)
{
	int ret;

	if (!ts_data || IS_ERR(ts_data))
		return -EINVAL;

	ret = fts_write_reg(0x9A, (on & 0x1) ? 5 : 0);
	if (ret < 0) {
		if (debug_log_level)
			FTS_ERROR("Set palm sensor switch failed!\n");
	} else {
		if (debug_log_level >= 3)
			FTS_INFO("Set palm sensor switch: %d\n", on & 0x1);
	}
	return ret;
}

int fts_test_write_command(u8 cmd)
{
	int ret = fts_write(&cmd, 1);

	return ret > 0 ? 0 : ret;
}
