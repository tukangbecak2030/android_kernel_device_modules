// SPDX-License-Identifier: GPL-2.0
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/bitmap.h>
#include <linux/cpumask.h>
#include <linux/cpufreq.h>
#include <linux/pm_qos.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/module.h>
#include <linux/vseq.h>

#include "xiaomi_touch.h"

extern xiaomi_touch_t xiaomi_touch;

#define TOUCH_ERR(fmt, args...) \
	do { if (current_log_level) printk(KERN_INFO "[MI_TP_E][%s:%d]: " fmt, \
	     __func__, __LINE__, ##args); } while (0)
#define TOUCH_INFO(fmt, args...) \
	do { if (current_log_level >= 3) printk(KERN_INFO "[MI_TP_I][%s:%d]: " fmt, \
	     __func__, __LINE__, ##args); } while (0)
#define TOUCH_DBG(fmt, args...) \
	do { if (current_log_level >= 4) printk(KERN_INFO "[MI_TP_D][%s:%d]: " fmt, \
	     __func__, __LINE__, ##args); } while (0)
#define TOUCH_VRB(fmt, args...) \
	do { if (current_log_level >= 5) printk(KERN_INFO "[MI_TP_V][%s:%d]: " fmt, \
	     __func__, __LINE__, ##args); } while (0)

struct __packed __aligned(4) xiaomi_touch_irq_boost {
	u8  enable;
	u8  normal_boost_support;        /* +0x2A25 */
	u8  game_boost_support;          /* +0x2A26 */
	u8  need_boost;                  /* +0x2A27 */
	u8  cpu_mask_valid;              /* +0x2A28 */
	u8  cpu_mask_applied;            /* +0x2A29 */
	u8  boosting;                    /* +0x2A2A */
	u8  pad_2a2b;                    /* +0x2A2B */
	int count;                       /* +0x2A2C */
	int normal_freq_num;             /* +0x2A30 */
	int game_freq_num;               /* +0x2A34 */
	int policy_num;                  /* +0x2A38 */
	u32 pad_2a3c;                    /* +0x2A3C */
	u32 *freq;                       /* +0x2A40 */
	u32 *normal_freq;                /* +0x2A48 */
	u32 *game_freq;                  /* +0x2A50 */
	struct cpumask *cpu_mask;        /* +0x2A58 */
	struct cpumask cpu_mask_normal;  /* +0x2A60 */
	struct cpumask cpu_mask_game;    /* +0x2A68 */
	struct freq_qos_request *qos;    /* +0x2A70 */
};

static_assert(sizeof(struct xiaomi_touch_irq_boost) == 0x54);
static_assert(sizeof(xiaomi_touch_data_t) == offsetof(xiaomi_touch_data_t, boost_state) + 0x54,
	      "boost view must end at 0x2A78");

struct xiaomi_touch_irq_boost *get_xiaomi_touch_boost_data(int id)
{
	xiaomi_touch_data_t *xiaomi_touch_data = get_xiaomi_touch_data(id);

	if (!xiaomi_touch_data)
		return NULL;
	return (struct xiaomi_touch_irq_boost *)xiaomi_touch_data->boost_state;
}

static void xiaomi_touch_set_cpumask(u32 mask, struct cpumask *out)
{
	int i;

	if (current_log_level >= 5)
		TOUCH_VRB("enter");
	cpumask_clear(out);                                       /* 0x49d0 */
	for (i = 0; i < 8; i++) {                                 /* 0x49dc */
		if (!(mask & BIT(i)))
			continue;
		cpumask_set_cpu(i, out);                              /* ldxr/stxr */
		if (current_log_level >= 3)
			TOUCH_INFO("set cpu[%d] mask", i);
	}
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
}

static void init_touch_irq_cpumask(int id, struct device_node *np)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(id);
	u32 val = 0;

	if (current_log_level >= 5)
		TOUCH_VRB("enter");
	if (!boost) {
		if (current_log_level)
			TOUCH_ERR("Invalid params");
		return;
	}

	if (of_property_read_u32(np, "normal_cpu_mask", &val) || !val) {
		if (current_log_level)
			TOUCH_ERR("no normal_cpumask or zero");
		boost->cpu_mask_normal.bits[0] = BITMAP_LAST_WORD_MASK(nr_cpu_ids);
	} else {
		if (current_log_level >= 3)
			TOUCH_INFO("normal cpumask %x", val);
		boost->cpu_mask_valid = 1;                            /* 0x2A28 */
		xiaomi_touch_set_cpumask(val, &boost->cpu_mask_normal);
	}

	if (of_property_read_u32(np, "game_cpu_mask", &val) || !val) {
		if (current_log_level)
			TOUCH_ERR("no game_cpumask or zero");
		boost->cpu_mask_game.bits[0] = BITMAP_LAST_WORD_MASK(nr_cpu_ids);
	} else {
		if (current_log_level >= 3)
			TOUCH_INFO("game cpumask %x", val);
		boost->cpu_mask_valid = 1;
		xiaomi_touch_set_cpumask(val, &boost->cpu_mask_game);
	}

	boost->cpu_mask_applied = 0;
	boost->cpu_mask = &boost->cpu_mask_normal;                /* 0x2A58 */
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
}

static void init_touch_irq_boost(int id, struct device_node *np)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(id);
	struct cpufreq_policy *policy;
	int num_policy = 0, i, cpu, cnt, ret;

	if (current_log_level >= 5)
		TOUCH_VRB("enter");
	if (!boost) {
		if (current_log_level)
			TOUCH_ERR("Invalid params");
		return;
	}

	boost->normal_boost_support =
		!!of_find_property(np, "normal_boost_support", NULL); /* 0x2A25 */
	boost->game_boost_support =
		!!of_find_property(np, "game_boost_support", NULL);   /* 0x2A26 */
	if (!boost->normal_boost_support && !boost->game_boost_support) {
		if (current_log_level)
			TOUCH_ERR("not support irq boost");
		return;
	}
	if (current_log_level >= 3)
		TOUCH_INFO("normal boost: %d, game boost: %d",
			   boost->normal_boost_support, boost->game_boost_support);

	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (current_log_level >= 3)
			TOUCH_INFO("policy[%d]: first:%d, min:%d, max:%d",
				   num_policy, cpu, policy->min, policy->max);
		cpu = cpumask_last(policy->related_cpus);
		if (current_log_level >= 3)
			TOUCH_INFO("last cpu: %d", cpu);
		cpufreq_cpu_put(policy);
		num_policy++;
	}
	if (num_policy == 0) {
		boost->need_boost = 0;                                 /* 0x2A27 */
		boost->normal_boost_support = 0;                       /* 0x2A25 */
		boost->game_boost_support = 0;                         /* 0x2A26 */
		if (current_log_level)
			TOUCH_ERR("cpu no policy");
		return;
	}

	cnt = of_property_count_u32_elems(np, "normal_irq_boost_target");
	if (cnt < 1) {
		if (current_log_level)
			TOUCH_ERR("no need normal touch boost");
		boost->normal_boost_support = 0;                       /* 0x2A25 */
	} else {
		if (current_log_level >= 3)
			TOUCH_INFO("normal boost freq num: %d", cnt);
		boost->normal_freq_num = min(cnt, num_policy);         /* 0x2A30 */
		boost->normal_freq = kcalloc(boost->normal_freq_num,
					     sizeof(u32), GFP_KERNEL);
		if (!boost->normal_freq) {
			if (current_log_level)
				TOUCH_ERR("kcalloc normal freq mem failed!");
			boost->normal_boost_support = 0;
		} else {
			ret = of_property_read_u32_array(np, "normal_irq_boost_target",
					boost->normal_freq, boost->normal_freq_num);
			if (current_log_level >= 3)
				TOUCH_INFO("normal target freq: %d",
					   boost->normal_freq[0]);
			if (ret < 0)
				memset(boost->normal_freq, 0,
				       boost->normal_freq_num * sizeof(u32));
		}
	}

	cnt = of_property_count_u32_elems(np, "game_irq_boost_target");
	if (cnt < 1) {
		if (current_log_level)
			TOUCH_ERR("no need game touch boost");
		boost->game_boost_support = 0;                         /* 0x2A26 */
	} else {
		if (current_log_level >= 3)
			TOUCH_INFO("game boost freq num: %d", cnt);
		boost->game_freq_num = min(cnt, num_policy);           /* 0x2A34 */
		boost->game_freq = kcalloc(boost->game_freq_num,
					   sizeof(u32), GFP_KERNEL);
		if (!boost->game_freq) {
			if (current_log_level)
				TOUCH_ERR("kcalloc game freq mem failed!");
			boost->game_boost_support = 0;
		} else {
			ret = of_property_read_u32_array(np, "game_irq_boost_target",
					boost->game_freq, boost->game_freq_num);
			if (current_log_level >= 3)
				TOUCH_INFO("game target freq: %d",
					   boost->game_freq[0]);
			if (ret < 0)
				memset(boost->game_freq, 0,
				       boost->game_freq_num * sizeof(u32));
		}
	}

	boost->policy_num = max(boost->normal_freq_num, boost->game_freq_num); /* 0x2A38 */
	if (boost->policy_num == 0) {
		if (current_log_level)
			TOUCH_ERR("policy_num is 0, disable boost_support");
		goto disable;
	}
	boost->qos = kcalloc(boost->policy_num,
			     sizeof(struct freq_qos_request), GFP_KERNEL);
	if (!boost->qos) {
		if (current_log_level)
			TOUCH_ERR("qos kcalloc failed, disable touch boost");
		goto disable;
	}

	if (current_log_level >= 3)
		TOUCH_INFO("cpu: %d, policy num: %d", cpu, boost->policy_num);

	i = 0;
	for_each_possible_cpu(cpu) {
		if (i >= boost->policy_num)
			break;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		freq_qos_add_request(&policy->constraints, &boost->qos[i],
				     FREQ_QOS_MIN, 0);
		cpu = cpumask_last(policy->related_cpus);
		if (current_log_level >= 3)
			TOUCH_INFO("last cpu: %d", cpu);
		cpufreq_cpu_put(policy);
		i++;
	}

	boost->count      = boost->normal_freq_num;                /* 0x2A2C */
	boost->freq       = boost->normal_freq;                    /* 0x2A40 */
	boost->need_boost = boost->normal_boost_support;           /* 0x2A27 */
	if (current_log_level >= 3)
		TOUCH_INFO("normal boost num %d, game boost num: %d, policy num: %d",
			   boost->normal_freq_num, boost->game_freq_num,
			   boost->policy_num);
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
	return;

disable:
	boost->need_boost = 0;                                     /* 0x2A27 */
	boost->normal_boost_support = 0;                           /* 0x2A25 */
	boost->game_boost_support = 0;                             /* 0x2A26 */
	kfree(boost->normal_freq);
	kfree(boost->game_freq);
	boost->normal_freq = NULL;
	boost->game_freq = NULL;
}

void init_touch_irq(int id, struct device_node *np)
{
	init_touch_irq_cpumask(id, np);
	init_touch_irq_boost(id, np);
}
EXPORT_SYMBOL(init_touch_irq);

void touch_irq_boost_switch(int irq, int enable)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(irq);
	static u8 gamemode;
	u8 mode = enable & 1;

	if (current_log_level >= 5)
		TOUCH_VRB("enabled0:%d, enabled:%d, normal:%d, game:%d",
			  gamemode,
			  boost ? mode : -1,
			  boost ? boost->normal_boost_support : -1,
			  boost ? boost->game_boost_support : -1);
	if (!boost)
		return;
	boost->enable = mode;                                       /* 0x2A24 */
	if (boost->enable == gamemode)
		return;
	if (!boost->normal_boost_support && !boost->game_boost_support)
		return;

	if (mode) {
		boost->need_boost = boost->game_boost_support;   /* 0x2A27 = 0x2A26 */
		boost->cpu_mask   = &boost->cpu_mask_game;       /* 0x2A58 = &0x2A68 */
		boost->count      = boost->game_freq_num;        /* 0x2A2C = 0x2A34 */
		boost->freq       = boost->game_freq;            /* 0x2A40 = 0x2A50 */
		if (boost->game_boost_support && current_log_level >= 4)
			TOUCH_DBG("switch game mode, target freq: %d",
				  boost->freq[0]);
	} else {
		boost->need_boost = boost->normal_boost_support; /* 0x2A27 = 0x2A25 */
		boost->cpu_mask   = &boost->cpu_mask_normal;     /* 0x2A58 = &0x2A60 */
		boost->count      = boost->normal_freq_num;      /* 0x2A2C = 0x2A30 */
		boost->freq       = boost->normal_freq;          /* 0x2A40 = 0x2A48 */
		if (boost->normal_boost_support && current_log_level >= 4)
			TOUCH_DBG("switch normal mode, target freq: %d",
				  boost->freq[0]);
	}
	boost->cpu_mask_applied = 0;                                /* 0x2A29 */
	gamemode = boost->enable;
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
}
EXPORT_SYMBOL(touch_irq_boost_switch);

void remove_touch_irq_boost(int irq)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(irq);
	int i;

	if (current_log_level >= 5)
		TOUCH_VRB("need_boost:%d", boost ? boost->need_boost : -1);
	if (!boost)
		return;
	if (!boost->need_boost)                                     /* 0x2A27 */
		return;
	for (i = 0; i < boost->policy_num; i++)
		freq_qos_remove_request(&boost->qos[i]);
	kfree(boost->normal_freq);
	kfree(boost->game_freq);
	kfree(boost->qos);
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
}
EXPORT_SYMBOL(remove_touch_irq_boost);

void touch_irq_cpumask(int irq)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(irq);

	if (current_log_level >= 5)
		TOUCH_VRB("enter");
	if (!boost)
		return;
	if (!boost->cpu_mask_valid)                                 /* 0x2A28 */
		return;
	if (!boost->cpu_mask)                                       /* 0x2A58 */
		return;
	if (boost->cpu_mask_applied) {                              /* 0x2A29 */
		if (current_log_level >= 5)
			TOUCH_VRB("exit");
		return;
	}
	set_cpus_allowed_ptr(current, boost->cpu_mask);
	boost->cpu_mask_applied = 1;
	if (current_log_level >= 4)
		TOUCH_DBG("set tp irq cpu mask");
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
}
EXPORT_SYMBOL(touch_irq_cpumask);

void touch_irq_boost(int irq)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(irq);
	int i;

	if (current_log_level >= 5)
		TOUCH_VRB("enter");
	if (!boost)
		goto invalid;
	if (!boost->need_boost)                                     /* 0x2A27 */
		goto invalid;
	if (boost->boosting) {                                      /* 0x2A2A */
		if (current_log_level >= 5)
			TOUCH_VRB("exit");
		return;
	}
	boost->boosting = 1;
	for (i = 0; i < boost->count; i++) {
		freq_qos_update_request(&boost->qos[i], boost->freq[i]);
		if (current_log_level >= 4)
			TOUCH_DBG("boost cpu, target freq: %d", boost->freq[i]);
	}
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
	return;
invalid:
	if (current_log_level >= 5)
		TOUCH_VRB("Invalid params");
}

void touch_irq_boost_release(int irq)
{
	struct xiaomi_touch_irq_boost *boost = get_xiaomi_touch_boost_data(irq);
	int i;

	if (current_log_level >= 5)
		TOUCH_VRB("enter");
	if (!boost) {
		if (current_log_level >= 5)
			TOUCH_VRB("Invalid params");
		return;
	}
	if (boost->boosting) {                                      /* 0x2A2A */
		boost->boosting = 0;
		for (i = 0; i < boost->policy_num; i++)
			freq_qos_update_request(&boost->qos[i], 0);
		if (current_log_level >= 4)
			TOUCH_DBG("boost cpu release");
	}
	if (current_log_level >= 5)
		TOUCH_VRB("exit");
}

u8 scp_tp_mistouch_close;
