// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm Secure Buffer (hyp_assign_table) implementation backed by
 * mainline qcom_scm_assign_mem().
 *
 * Copyright (C) 2011 Google, Inc
 * Copyright (c) 2011-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/errno.h>
#include <linux/export.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <soc/qcom/secure_buffer.h>

static DEFINE_MUTEX(secure_buffer_mutex);

static int build_vmid_bitmask(const u32 *vm_list, int nelems, u64 *mask)
{
	u64 bits = 0;
	int i;

	for (i = 0; i < nelems; i++) {
		if (vm_list[i] >= BITS_PER_TYPE(u64))
			return -EINVAL;
		bits |= BIT_ULL(vm_list[i]);
	}

	*mask = bits;
	return 0;
}

int hyp_assign_table(struct sg_table *table,
		     u32 *source_vm_list, int source_nelems,
		     int *dest_vmids, int *dest_perms,
		     int dest_nelems)
{
	struct qcom_scm_vmperm *dest_info;
	struct qcom_scm_vmperm *rollback_info = NULL;
	struct scatterlist *sg;
	u64 src_mask, dst_mask = 0;
	unsigned int i, assigned = 0;
	int ret;

	if (!table || !table->sgl || !table->nents ||
	    !source_vm_list || source_nelems <= 0 ||
	    !dest_vmids || !dest_perms || dest_nelems <= 0)
		return -EINVAL;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	ret = build_vmid_bitmask(source_vm_list, source_nelems, &src_mask);
	if (ret)
		return ret;

	dest_info = kcalloc(dest_nelems, sizeof(*dest_info), GFP_KERNEL);
	if (!dest_info)
		return -ENOMEM;

	for (i = 0; i < dest_nelems; i++) {
		if (dest_vmids[i] < 0 || dest_vmids[i] >= BITS_PER_TYPE(u64)) {
			kfree(dest_info);
			return -EINVAL;
		}
		dest_info[i].vmid = dest_vmids[i];
		dest_info[i].perm = dest_perms[i];
		dst_mask |= BIT_ULL(dest_vmids[i]);
	}

	mutex_lock(&secure_buffer_mutex);

	for_each_sg(table->sgl, sg, table->nents, i) {
		phys_addr_t phys = page_to_phys(sg_page(sg));
		u64 cur_src = src_mask;

		ret = qcom_scm_assign_mem(phys, sg->length, &cur_src,
					  dest_info, dest_nelems);
		if (ret) {
			pr_err("qcom-secure-buf: assign failed at sg[%u] phys=%pa len=%u ret=%d\n",
			       i, &phys, sg->length, ret);
			break;
		}
		assigned++;
	}

	if (ret && assigned > 0) {
		bool rollback_failed = false;

		rollback_info = kcalloc(source_nelems, sizeof(*rollback_info),
					GFP_KERNEL);
		if (rollback_info) {
			for (i = 0; i < source_nelems; i++) {
				rollback_info[i].vmid = source_vm_list[i];
				rollback_info[i].perm =
					(source_vm_list[i] == VMID_HLOS) ?
					(PERM_READ | PERM_WRITE | PERM_EXEC) :
					msm_secure_get_vmid_perms(source_vm_list[i]);
			}

			for_each_sg(table->sgl, sg, assigned, i) {
				u64 cur_dst = dst_mask;

				if (qcom_scm_assign_mem(page_to_phys(sg_page(sg)),
							sg->length, &cur_dst,
							rollback_info,
							source_nelems))
					rollback_failed = true;
			}
			kfree(rollback_info);
		} else {
			rollback_failed = true;
		}

		if (rollback_failed)
			ret = -EADDRNOTAVAIL;
	}

	mutex_unlock(&secure_buffer_mutex);
	kfree(dest_info);
	return ret;
}
EXPORT_SYMBOL_GPL(hyp_assign_table);

const char *msm_secure_vmid_to_string(int secure_vmid)
{
	switch (secure_vmid) {
	case VMID_TZ:
		return "VMID_TZ";
	case VMID_HLOS:
		return "VMID_HLOS";
	case VMID_CP_TOUCH:
		return "VMID_CP_TOUCH";
	case VMID_CP_BITSTREAM:
		return "VMID_CP_BITSTREAM";
	case VMID_CP_PIXEL:
		return "VMID_CP_PIXEL";
	case VMID_CP_NON_PIXEL:
		return "VMID_CP_NON_PIXEL";
	case VMID_CP_CAMERA:
		return "VMID_CP_CAMERA";
	case VMID_HLOS_FREE:
		return "VMID_HLOS_FREE";
	case VMID_MSS_MSA:
		return "VMID_MSS_MSA";
	case VMID_MSS_NONMSA:
		return "VMID_MSS_NONMSA";
	case VMID_CP_SEC_DISPLAY:
		return "VMID_CP_SEC_DISPLAY";
	case VMID_CP_APP:
		return "VMID_CP_APP";
	case VMID_LPASS:
		return "VMID_LPASS";
	case VMID_WLAN:
		return "VMID_WLAN";
	case VMID_WLAN_CE:
		return "VMID_WLAN_CE";
	case VMID_CP_SPSS_SP:
		return "VMID_CP_SPSS_SP";
	case VMID_CP_CAMERA_PREVIEW:
		return "VMID_CP_CAMERA_PREVIEW";
	case VMID_CP_SPSS_SP_SHARED:
		return "VMID_CP_SPSS_SP_SHARED";
	case VMID_CP_SPSS_HLOS_SHARED:
		return "VMID_CP_SPSS_HLOS_SHARED";
	case VMID_ADSP_HEAP:
		return "VMID_ADSP_HEAP";
	case VMID_CP_CDSP:
		return "VMID_CP_CDSP";
	case VMID_NAV:
		return "VMID_NAV";
	case VMID_TVM:
		return "VMID_TVM";
	case VMID_OEMVM:
		return "VMID_OEMVM";
	case VMID_INVAL:
		return "VMID_INVAL";
	default:
		return "Unknown VMID";
	}
}
EXPORT_SYMBOL_GPL(msm_secure_vmid_to_string);

u32 msm_secure_get_vmid_perms(u32 vmid)
{
	if (vmid == VMID_CP_SEC_DISPLAY)
		return PERM_READ;
	else if (vmid == VMID_CP_CDSP)
		return PERM_READ | PERM_WRITE | PERM_EXEC;
	else
		return PERM_READ | PERM_WRITE;
}
EXPORT_SYMBOL_GPL(msm_secure_get_vmid_perms);

int page_accessible(unsigned long pfn)
{
	return 1;
}
EXPORT_SYMBOL_GPL(page_accessible);

MODULE_DESCRIPTION("Qualcomm Secure Buffer helper");
MODULE_LICENSE("GPL");
