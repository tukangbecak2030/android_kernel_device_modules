/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _UFS_XIAOMI_H
#define _UFS_XIAOMI_H

#include <linux/completion.h>
#include <linux/types.h>
#include <linux/stddef.h>

int ufshcd_query_descriptor_retry_xm(struct ufs_hba *hba, enum query_opcode opcode,
				     enum desc_idn idn, u8 index, u8 selector,
				     u8 *desc_buf, int *buf_len);
int ufshcd_read_desc_param_sel(struct ufs_hba *hba, enum desc_idn desc_id,
			       u8 desc_index, u8 selector, u8 param_offset,
			       u8 *param_read_buf, u8 param_size);
struct ufs_xiaomi_ctx *get_ufs_xiaomi(void);
void ufshcd_xiaomi_config_sdev(struct scsi_device *sdev);

struct ufs_xiaomi_ctx {
	u8 __reserved_1[0x5c];
	u32 dl_pa_init_err_cnt;		/* +0x5c */
	u32 dl_pa_error_ind_received;	/* +0x60 */
	u32 dme_err_cnt;		/* +0x64 */
	u64 err_state;			/* +0x68 */
	u8 err_reason[10][32];		/* +0x70..+0x1af */
	u8 __reserved_2[0x1b8 - 0x1b0];
	struct scsi_device *lun2_sdev;
	u8 __reserved_3[0x3b0 - 0x1c0];
	struct scsi_device *lun2_sdev_shadow;
	u8 __reserved_4[0x470 - 0x3b8];
	struct completion ready;
};

#endif /* _UFS_XIAOMI_H */
