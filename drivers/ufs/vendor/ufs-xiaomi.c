// SPDX-License-Identifier: GPL-2.0

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/stddef.h>
#include <ufs/ufs.h>
#include <ufs/ufshcd.h>

int ufshcd_query_descriptor_retry(struct ufs_hba *hba, enum query_opcode opcode,
				  enum desc_idn idn, u8 index, u8 selector,
				  u8 *desc_buf, int *buf_len);

#include "ufs-xiaomi.h"

static struct ufs_xiaomi_ctx ufs_xiaomi = {
	.ready = COMPLETION_INITIALIZER(ufs_xiaomi.ready),
};

static_assert(sizeof(struct ufs_xiaomi_ctx) == 0x490);
static_assert(offsetof(struct ufs_xiaomi_ctx, ready) == 0x470);

struct ufs_xiaomi_ctx *get_ufs_xiaomi(void)
{
	return &ufs_xiaomi;
}
EXPORT_SYMBOL(get_ufs_xiaomi);

int ufshcd_query_descriptor_retry_xm(struct ufs_hba *hba, enum query_opcode opcode,
				     enum desc_idn idn, u8 index, u8 selector,
				     u8 *desc_buf, int *buf_len)
{
	return ufshcd_query_descriptor_retry(hba, opcode, idn, index, selector,
					     desc_buf, buf_len);
}
EXPORT_SYMBOL_GPL(ufshcd_query_descriptor_retry_xm);

int ufshcd_read_desc_param_sel(struct ufs_hba *hba, enum desc_idn desc_id,
			       u8 desc_index, u8 selector, u8 param_offset,
			       u8 *param_read_buf, u8 param_size)
{
	u8 *desc_buf;
	int ret;
	int buff_len = QUERY_DESC_MAX_SIZE;
	bool is_kmalloc;

	/* safety check */
	if (desc_id >= QUERY_DESC_IDN_MAX || !param_size)
		return -EINVAL;

	/* check whether we need temp memory */
	is_kmalloc = param_offset != 0 || param_size < QUERY_DESC_MAX_SIZE;
	if (is_kmalloc) {
		desc_buf = kzalloc(QUERY_DESC_MAX_SIZE, GFP_KERNEL | __GFP_ZERO);
		if (!desc_buf)
			return -ENOMEM;
	} else {
		desc_buf = param_read_buf;
	}

	ret = ufshcd_query_descriptor_retry(hba, UPIU_QUERY_OPCODE_READ_DESC,
					    desc_id, desc_index, selector,
					    desc_buf, &buff_len);
	if (ret) {
		dev_err(hba->dev, "%s: Failed reading descriptor. desc_id %d, desc_index %d, param_offset %d, ret %d\n",
			__func__, desc_id, desc_index, param_offset, ret);
		goto out;
	}

	/* update descriptor length */
	buff_len = desc_buf[QUERY_DESC_LENGTH_OFFSET];

	if (param_offset >= buff_len) {
		dev_err(hba->dev, "%s: Invalid offset 0x%x in descriptor IDN 0x%x, length 0x%x\n",
			__func__, param_offset, desc_id, buff_len);
		ret = -EINVAL;
		goto out;
	}

	/* sanity check */
	if (desc_buf[QUERY_DESC_DESC_TYPE_OFFSET] != desc_id) {
		dev_err(hba->dev, "%s: invalid desc_id %d in descriptor header\n",
			__func__, desc_buf[QUERY_DESC_DESC_TYPE_OFFSET]);
		ret = -EINVAL;
		goto out;
	}

	if (is_kmalloc) {
		/* make sure we don't copy more data than available */
		memcpy(param_read_buf, &desc_buf[param_offset],
		       min_t(u32, param_size, buff_len - param_offset));
	}
out:
	if (is_kmalloc)
		kfree(desc_buf);
	return ret;
}
EXPORT_SYMBOL_GPL(ufshcd_read_desc_param_sel);

void ufshcd_xiaomi_config_sdev(struct scsi_device *sdev)
{
	if (sdev->lun == 2) {
		ufs_xiaomi.lun2_sdev = sdev;
		ufs_xiaomi.lun2_sdev_shadow = sdev;
		complete(&ufs_xiaomi.ready);
	}
}
