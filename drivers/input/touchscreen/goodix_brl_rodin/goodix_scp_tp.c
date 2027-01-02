// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/notifier.h>
#include <linux/interrupt.h>
#include <linux/pm_qos.h>
#include <linux/pinctrl/consumer.h>
#include <linux/soc/mediatek/mtk_tinysys_ipi.h>

#include "goodix_ts_core.h"
#include <scp_rv.h>   /* scp_ipidev/scp_A_*_notify/scp_get_reserve_mem_*/
static void scp_tp_gesture_process_work_fun(struct work_struct *work);
static void scp_tp_sendparam_work_fun(struct work_struct *work);
static int scp_tp_ipi_handler(unsigned int ipi_id, void *prdata, void *data, unsigned int len);
void goodix_scp_gesture(void);
int goodix_gesture_10diff_write(struct goodix_ts_core *cd, u8 type);
void goodix_readprint_debuginfo(struct goodix_ts_core *cd);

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

extern struct goodix_ts_core *get_goodix_core_data(void);	/* :1644 */
extern struct goodix_module goodix_modules;			/* :58 */

struct scp_tp_params scp_tp_param;
u8 goodix_scp_tp_mistouch_close;
bool wait_scp_ack;
u64 ddr_phys_addr;
u64 ddr_virt_addr;
u64 ddr_phys_addr_size;

static wait_queue_head_t ap_wait_queue;
struct work_struct scp_tp_gesture_process_work;
struct delayed_work scp_tp_sendparam_work;
static u32 notify_payload[3];
static int scp_tp_scp_ready_notifier_call(struct notifier_block *nb,
					  unsigned long action, void *v);
static struct notifier_block scp_tp_scp_ready_notifier = {
	.notifier_call = scp_tp_scp_ready_notifier_call,
};

void scp_tp_get_reserve_mem(void)
{
	ddr_phys_addr = scp_get_reserve_mem_phys(SCP_THP_MEM_ID);	/* mov w0,#0x16 */
	ddr_virt_addr = scp_get_reserve_mem_virt(SCP_THP_MEM_ID);
	ddr_phys_addr_size = scp_get_reserve_mem_size(SCP_THP_MEM_ID);

	if (debug_log_level >= 3)
		ts_info("ddr_phys_addr=%llx,ddr_virt_addr=%llx,ddr_phys_addr_size=%llu",
			ddr_phys_addr, ddr_virt_addr, ddr_phys_addr_size);

	if (!ddr_phys_addr_size || !ddr_virt_addr || !ddr_phys_addr) {
		if (debug_log_level)
			ts_err("scp_tp_get_reserve_mem fail");
	}
}

int scp_tp_ipi_send(u32 arg0, u32 arg1, u32 arg2, u32 arg3)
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
			ts_err("scp_tp_ipi_send error, ret = %d", ret);
	}
	return ret;
}

int scp_tp_sendparam(void)
{
	if (!ddr_phys_addr) {
		if (debug_log_level)
			ts_err("ddr_phys_addr is null");
		return 1;
	}

	if (debug_log_level >= 3) {
		ts_info("ddr_virt_addr=0x%llx, ddr_phys_addr=0x%llx, ddr_phys_addr_size=%llx, sizeof(struct scp_tp_params)=%lu",
			ddr_virt_addr, ddr_phys_addr, ddr_phys_addr_size,
			sizeof(struct scp_tp_params));
		ts_info("scp_tp_param: 0x%x, %d\n",
			scp_tp_param.field_08, scp_tp_param.field_10);
	}

	memcpy((void *)ddr_virt_addr, &scp_tp_param, sizeof(scp_tp_param));

	return scp_tp_ipi_send(1, (u32)ddr_phys_addr,
			       (u32)ddr_phys_addr_size, 0);
}

int scp_tp_init(void)
{
	int ret;

	if (debug_log_level >= 3)
		ts_info("scp_tp_init in probe");

	init_waitqueue_head(&ap_wait_queue);

	INIT_WORK(&scp_tp_gesture_process_work, scp_tp_gesture_process_work_fun);

	INIT_DELAYED_WORK(&scp_tp_sendparam_work, scp_tp_sendparam_work_fun);

	ret = mtk_ipi_register(&scp_ipidev, IPI_IN_SCP_TP, scp_tp_ipi_handler,
			       NULL, notify_payload);
	if (ret) {
		if (debug_log_level)
			ts_err("touch_ipi_register error, ret = %d", ret);
	} else {
		scp_tp_get_reserve_mem();
		scp_A_register_notify(&scp_tp_scp_ready_notifier);
	}
	return ret;
}

void scp_tp_exit(void)
{
	if (debug_log_level >= 3)
		ts_info("scp_tp_exit in");

	scp_A_unregister_notify(&scp_tp_scp_ready_notifier);
}

static void scp_tp_gesture_process_work_fun(struct work_struct *work)
{
	if (debug_log_level >= 3)
		ts_info("gesture len=%d, type=%d, data_buf: %*ph\n",
			scp_tp_param.gesture_len, scp_tp_param.gesture_type,
			scp_tp_param.gesture_len, scp_tp_param.gesture_data);

	goodix_scp_gesture();
}

static void scp_tp_sendparam_work_fun(struct work_struct *work)
{
	static int retrycount;

	if (debug_log_level >= 3)
		ts_info("scp_tp_sendparam_work_fun enter");

	scp_tp_sendparam();
	usleep_range(15000, 16000);

	if (scp_tp_param.param0 == 1 && retrycount <= 4) {
		retrycount++;
		if (debug_log_level >= 3)
			ts_info("scp_tp_sendparam_work_fun retry %d", retrycount);
		schedule_delayed_work(&scp_tp_sendparam_work, msecs_to_jiffies(1000));
	}
}

static int scp_tp_ipi_handler(unsigned int ipi_id, void *prdata, void *data,
			      unsigned int len)
{
	u32 *msg = data;

	if (debug_log_level >= 3)
		ts_info("[scp-tp]: working status:%d, event:%d",
			scp_tp_param.param0, msg[0]);

	switch (msg[0]) {
	case 0x11:
	case 0x12:
	case 0x14:
		scp_tp_param.gesture_type = *(u32 *)(ddr_virt_addr + 0x28);
		scp_tp_param.gesture_len = *(u32 *)(ddr_virt_addr + 0x2c);
		memcpy(scp_tp_param.gesture_data,
		       (void *)(ddr_virt_addr + 0x30),
		       scp_tp_param.gesture_len);
		queue_work(system_percpu_wq, &scp_tp_gesture_process_work);
		break;

	case 0x13:
		if (debug_log_level >= 3)
			ts_info("get CMD_SCP2AP_GETPARAM\n");
		scp_tp_param.param0 = 2;
		break;

	case 0x15:
		wait_scp_ack = true;
		wake_up(&ap_wait_queue);
		break;

	case 0x16:
		if (debug_log_level >= 3)
			ts_info("get CMD_SCP2AP_REQPARAM, cur_state=%d\n",
				scp_tp_param.param0);
		if (scp_tp_param.param0 == 1 || scp_tp_param.param0 == 2)
			break;
		if (debug_log_level >= 3)
			ts_info("send param in CMD_SCP2AP_REQPARAM");
		scp_tp_param.param0 = 1;
		schedule_delayed_work(&scp_tp_sendparam_work, 0);
		break;

	case 0xf1:
		if (debug_log_level >= 3)
			ts_info("get CMD_SCP2AP_TEST0\n");
		break;

	default:
		if (debug_log_level >= 3)
			ts_info("unknow event from SCP: %*ph\n", len, data);
		break;
	}
	return 0;
}

int scp_tp_switch(u32 mode)
{
	struct goodix_ts_core *core_data = get_goodix_core_data();
	int ret = 0;

	if (debug_log_level >= 3)
		ts_info("[scp-tp]: switch to %d, gesture=0x%x",
			mode & 0x1, core_data->gesture_enabled);

	if (mode & 0x1) {
		if (scp_tp_param.param0 >= 2)
			scp_tp_param.param0 = 3;
		else
			goto not_ready;
		goto to_scp;
	}

	scp_tp_ipi_send(2, 0, (u32)core_data->gesture_enabled, 0);

	if (wait_scp_ack) {
		if (debug_log_level >= 3)
			ts_info("wait scp ack back, switch to ap");
	} else {
		if (wait_event_interruptible_timeout(ap_wait_queue, wait_scp_ack,
						     msecs_to_jiffies(50)) <= 0) {
			if (debug_log_level)
				ts_err("scp_tp_ipi_send error, switch to ap");
		} else {
			if (debug_log_level >= 3)
				ts_info("wait scp ack back, switch to ap");
		}
	}

	wait_scp_ack = false;
	if (scp_tp_param.param0 > 1) {
		scp_tp_param.param0 = 4;
		goto to_ap;
	}

not_ready:
	if (debug_log_level)
		ts_err("scp not ready, don't change state");
	if (!(mode & 0x1))
		goto to_ap;

to_scp:
	ret = pinctrl_select_state(core_data->pinctrl,
				   core_data->pin_sta_touch_mode_scp);
	if (ret < 0)
		goto pin_fail;
	return scp_tp_ipi_send(2, 1, (u32)core_data->gesture_enabled, 0);

to_ap:
	ret = pinctrl_select_state(core_data->pinctrl,
				   core_data->pin_sta_touch_mode_ap);
	if (ret >= 0)
		return ret;

pin_fail:
	if (debug_log_level)
		ts_err("Failed to select default pinstate, ret:%d", ret);
	return ret;
}

static int scp_tp_scp_ready_notifier_call(struct notifier_block *nb,
					  unsigned long action, void *v)
{
	struct goodix_ts_core *core_data = get_goodix_core_data();

	if (action == SCP_EVENT_READY) {
		goodix_scp_tp_mistouch_close = 0;
		if (scp_tp_param.param0 != 1) {
			if (debug_log_level >= 3)
				ts_info("send param in SCP_EVENT_READY");
			scp_tp_param.param0 = 1;
			schedule_delayed_work(&scp_tp_sendparam_work, 0);
		}
		if (debug_log_level >= 3)
			ts_info("get SCP_EVENT_READY");
		return 0;
	}

	if (action == SCP_EVENT_STOP) {
		goodix_scp_tp_mistouch_close = 1;
		cancel_delayed_work(&scp_tp_sendparam_work);
		if (scp_tp_param.param0 == 3) {
			if (debug_log_level >= 3)
				ts_info("switch to ap in SCP_EVENT_STOP");
			pinctrl_select_state(core_data->pinctrl,
					     core_data->pin_sta_touch_mode_ap);
			core_data->hw_ops->irq_enable(core_data, true);
			irq_set_irq_wake(core_data->irq, 1);
		}
		if (debug_log_level >= 3)
			ts_info("get SCP_EVENT_STOP");
		return 0;
	}
	return 0;
}

void goodix_scp_gesture(void)
{
	struct goodix_ts_core *core_data = get_goodix_core_data();

	pm_stay_awake(core_data->bus->dev);			/* [core+0x138]->[+8] */
	cpu_latency_qos_add_request(&core_data->pm_qos_req_irq, 0);

	mutex_lock(&goodix_modules.mutex);
	if (core_data->work_status == TP_GESTURE &&
	    goodix_gesture_ist(core_data) == 1) {
		mutex_unlock(&goodix_modules.mutex);
		cpu_latency_qos_remove_request(&core_data->pm_qos_req_irq);
	} else {
		mutex_unlock(&goodix_modules.mutex);
	}
	pm_relax(core_data->bus->dev);
}

int goodix_gesture_10diff_write(struct goodix_ts_core *cd, u8 type)
{
	struct goodix_ts_cmd cmd;
	int ret;

	memset(&cmd, 0, sizeof(cmd));
	cmd.len = 5;
	cmd.cmd = GOODIX_GESTURE_10DIFF_CMD;
	cmd.data[0] = ((type & 0xff) == 0) ? 1 : 0;

	ret = cd->hw_ops->send_cmd(cd, &cmd);
	if (ret) {
		if (debug_log_level)
			ts_err("[GESTURE CMD ERROR]failed send gesture_10diff cmd");
	}
	return 0;
}

void goodix_readprint_debuginfo(struct goodix_ts_core *cd)
{
	u8 buf[80];
	int ret;

	if (debug_log_level < 4)
		return;

	memset(buf, 0, sizeof(buf));
	ret = cd->hw_ops->read(cd, 0x10218, buf, sizeof(buf));
	if (ret) {
		if (debug_log_level)
			ts_err("failed get debug info\n");
	} else {
		if (debug_log_level >= 4)
			ts_debug("GF_DEBUG: %*ph\n", (int)sizeof(buf), buf);
	}
}
