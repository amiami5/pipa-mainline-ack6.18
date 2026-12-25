// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm Secure DMA-BUF Heap exporter backed by hyp_assign_table().
 *
 * Exposes per-VMID secure heaps under /dev/dma_heap/ for Widevine L1 /
 * Secure Video Path bring-up:
 *   - qcom,secure-bitstream  (VMID_CP_BITSTREAM)
 *   - qcom,secure-pixel      (VMID_CP_PIXEL)
 *   - qcom,secure-non-pixel  (VMID_CP_NON_PIXEL)
 *   - qcom,secure-display    (VMID_CP_SEC_DISPLAY)
 *
 * Pages are zeroed and cache-cleaned while owned by HLOS, then transferred
 * to the target VMID via hyp_assign_table(). CPU mmap/vmap/cpu_access are
 * rejected (-EPERM) so HLOS never triggers Stage-2 faults on protected pages.
 */

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/list.h>
#include <linux/mem-buf.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <soc/qcom/secure_buffer.h>

struct qcom_secure_heap {
	const char *name;
	int vmid;
	int perm;
	struct dma_heap *heap;
};

struct qcom_secure_buffer {
	struct qcom_secure_heap *sec_heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct sg_table sg_table;
	bool locked;
};

struct qcom_secure_attachment {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
	bool mapped;
};

static struct platform_device *secure_heap_pdev;

static const unsigned int alloc_orders[] = { 9, 8, 6, 4, 2, 0 }; /* 2MB..4KB */

static struct qcom_secure_heap qcom_secure_heaps[] = {
	{
		.name = "qcom,secure-bitstream",
		.vmid = VMID_CP_BITSTREAM,
		.perm = PERM_READ | PERM_WRITE,
	},
	{
		.name = "qcom,secure-pixel",
		.vmid = VMID_CP_PIXEL,
		.perm = PERM_READ | PERM_WRITE,
	},
	{
		.name = "qcom,secure-non-pixel",
		.vmid = VMID_CP_NON_PIXEL,
		.perm = PERM_READ | PERM_WRITE,
	},
	{
		.name = "qcom,secure-display",
		.vmid = VMID_CP_SEC_DISPLAY,
		.perm = PERM_READ,
	},
	{
		.name = "qcom,secure-app",
		.vmid = VMID_CP_APP,
		.perm = PERM_READ | PERM_WRITE,
	},
};

static int dup_sg_table(struct sg_table *from, struct sg_table *to)
{
	struct scatterlist *sg, *new_sg;
	int ret, i;

	ret = sg_alloc_table(to, from->orig_nents, GFP_KERNEL);
	if (ret)
		return ret;

	new_sg = to->sgl;
	for_each_sgtable_sg(from, sg, i) {
		sg_set_page(new_sg, sg_page(sg), sg->length, sg->offset);
		new_sg = sg_next(new_sg);
	}

	return 0;
}

static int qcom_secure_heap_attach(struct dma_buf *dmabuf,
				   struct dma_buf_attachment *attachment)
{
	struct qcom_secure_buffer *buffer = dmabuf->priv;
	struct qcom_secure_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = dup_sg_table(&buffer->sg_table, &a->table);
	if (ret) {
		kfree(a);
		return ret;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	a->mapped = false;
	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->list, &buffer->attachments);
	mutex_unlock(&buffer->lock);

	return 0;
}

static void qcom_secure_heap_detach(struct dma_buf *dmabuf,
				    struct dma_buf_attachment *attachment)
{
	struct qcom_secure_buffer *buffer = dmabuf->priv;
	struct qcom_secure_attachment *a = attachment->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->list);
	mutex_unlock(&buffer->lock);

	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *
qcom_secure_heap_map_dma_buf(struct dma_buf_attachment *attachment,
			     enum dma_data_direction direction)
{
	struct qcom_secure_attachment *a = attachment->priv;
	struct sg_table *table = &a->table;
	unsigned long attrs = attachment->dma_map_attrs | DMA_ATTR_SKIP_CPU_SYNC;
	int ret;

	ret = dma_map_sgtable(attachment->dev, table, direction, attrs);
	if (ret)
		return ERR_PTR(ret);

	a->mapped = true;
	return table;
}

static void qcom_secure_heap_unmap_dma_buf(struct dma_buf_attachment *attachment,
					   struct sg_table *table,
					   enum dma_data_direction direction)
{
	struct qcom_secure_attachment *a = attachment->priv;
	unsigned long attrs = attachment->dma_map_attrs | DMA_ATTR_SKIP_CPU_SYNC;

	a->mapped = false;
	dma_unmap_sgtable(attachment->dev, table, direction, attrs);
}

static int qcom_secure_heap_cpu_deny(struct dma_buf *dmabuf,
				     enum dma_data_direction direction)
{
	return -EPERM;
}

static int qcom_secure_heap_mmap(struct dma_buf *dmabuf,
				 struct vm_area_struct *vma)
{
	return -EPERM;
}

static int qcom_secure_heap_vmap(struct dma_buf *dmabuf,
				 struct iosys_map *map)
{
	return -EPERM;
}

static void free_sg_pages(struct sg_table *table)
{
	struct scatterlist *sg;
	int i;

	for_each_sgtable_sg(table, sg, i) {
		struct page *page = sg_page(sg);

		if (page)
			__free_pages(page, get_order(sg->length));
	}
}

static void qcom_secure_heap_release(struct dma_buf *dmabuf)
{
	struct qcom_secure_buffer *buffer = dmabuf->priv;
	u32 src_vmid = buffer->sec_heap->vmid;
	int dest_vmid = VMID_HLOS;
	int dest_perm = PERM_READ | PERM_WRITE | PERM_EXEC;
	int ret = 0;

	/* Destroy any SHM bridge / metadata while pages are still protected. */
	mem_buf_unregister_secure_dmabuf(dmabuf);

	if (buffer->locked) {
		ret = hyp_assign_table(&buffer->sg_table, &src_vmid, 1,
				       &dest_vmid, &dest_perm, 1);
		if (ret) {
			pr_err("qcom-secure-heap: failed to unlock %s (%lu bytes, ret=%d); leaking pages safely\n",
			       buffer->sec_heap->name, buffer->len, ret);
		} else {
			buffer->locked = false;
		}
	}

	if (!ret)
		free_sg_pages(&buffer->sg_table);

	sg_free_table(&buffer->sg_table);
	kfree(buffer);
}

static const struct dma_buf_ops qcom_secure_heap_buf_ops = {
	.attach = qcom_secure_heap_attach,
	.detach = qcom_secure_heap_detach,
	.map_dma_buf = qcom_secure_heap_map_dma_buf,
	.unmap_dma_buf = qcom_secure_heap_unmap_dma_buf,
	.begin_cpu_access = qcom_secure_heap_cpu_deny,
	.end_cpu_access = qcom_secure_heap_cpu_deny,
	.mmap = qcom_secure_heap_mmap,
	.vmap = qcom_secure_heap_vmap,
	.release = qcom_secure_heap_release,
};

static struct page *alloc_secure_chunk(unsigned long size,
				       unsigned int max_order)
{
	gfp_t high_gfp = (GFP_HIGHUSER | __GFP_ZERO | __GFP_COMP |
			  __GFP_NOWARN | __GFP_NORETRY) & ~__GFP_RECLAIM;
	int i;

	for (i = 0; i < ARRAY_SIZE(alloc_orders); i++) {
		unsigned int order = alloc_orders[i];
		gfp_t gfp = order ? high_gfp : (GFP_HIGHUSER | __GFP_ZERO);
		struct page *page;

		if (size < (PAGE_SIZE << order) || order > max_order)
			continue;

		page = alloc_pages(gfp, order);
		if (page)
			return page;
	}
	return NULL;
}

static int alloc_secure_sg_table(struct sg_table *table, unsigned long len)
{
	unsigned long remaining = len;
	unsigned int max_order = alloc_orders[0];
	struct list_head pages;
	struct page *page, *tmp;
	struct scatterlist *sg;
	unsigned int nents = 0;
	int ret;

	/*
	 * Prefer a single contiguous high-order block for <= 4MB allocations
	 * (e.g. OEMCrypto scratch/bitstream buffers) so QSEECom SHM bridge
	 * sees sgt->nents == 1.
	 */
	if (is_power_of_2(len) && get_order(len) <= MAX_PAGE_ORDER) {
		unsigned int order = get_order(len);
		gfp_t gfp = (GFP_HIGHUSER | __GFP_ZERO | __GFP_COMP |
			     __GFP_NOWARN | __GFP_NORETRY);

		page = alloc_pages(gfp, order);
		if (page) {
			ret = sg_alloc_table(table, 1, GFP_KERNEL);
			if (ret) {
				__free_pages(page, order);
				return ret;
			}
			sg_set_page(table->sgl, page, len, 0);
			return 0;
		}
	}

	INIT_LIST_HEAD(&pages);
	while (remaining > 0) {
		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			goto err_free_pages;
		}

		page = alloc_secure_chunk(remaining, max_order);
		if (!page) {
			ret = -ENOMEM;
			goto err_free_pages;
		}

		list_add_tail(&page->lru, &pages);
		remaining -= page_size(page);
		max_order = compound_order(page);
		nents++;
	}

	ret = sg_alloc_table(table, nents, GFP_KERNEL);
	if (ret)
		goto err_free_pages;

	sg = table->sgl;
	list_for_each_entry_safe(page, tmp, &pages, lru) {
		sg_set_page(sg, page, page_size(page), 0);
		sg = sg_next(sg);
		list_del(&page->lru);
	}
	return 0;

err_free_pages:
	list_for_each_entry_safe(page, tmp, &pages, lru) {
		list_del(&page->lru);
		__free_pages(page, compound_order(page));
	}
	return ret;
}

static void clean_inval_sg_before_lock(struct sg_table *table)
{
	struct device *dev = &secure_heap_pdev->dev;

	if (!dma_map_sgtable(dev, table, DMA_BIDIRECTIONAL, 0))
		dma_unmap_sgtable(dev, table, DMA_BIDIRECTIONAL, 0);
}

static struct dma_buf *qcom_secure_heap_allocate(struct dma_heap *heap,
						 unsigned long len,
						 u32 fd_flags,
						 u64 heap_flags)
{
	struct qcom_secure_heap *sec_heap = dma_heap_get_drvdata(heap);
	struct qcom_secure_buffer *buffer;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct dma_buf *dmabuf;
	u32 src_vmid = VMID_HLOS;
	int dest_vmid = sec_heap->vmid;
	int dest_perm = sec_heap->perm;
	int ret;

	len = PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->sec_heap = sec_heap;
	buffer->len = len;

	ret = alloc_secure_sg_table(&buffer->sg_table, len);
	if (ret) {
		kfree(buffer);
		return ERR_PTR(ret);
	}

	/* Flush & invalidate zeroed pages before transferring ownership out of HLOS. */
	clean_inval_sg_before_lock(&buffer->sg_table);

	ret = hyp_assign_table(&buffer->sg_table, &src_vmid, 1,
			       &dest_vmid, &dest_perm, 1);
	if (ret) {
		if (ret != -EADDRNOTAVAIL)
			free_sg_pages(&buffer->sg_table);
		sg_free_table(&buffer->sg_table);
		kfree(buffer);
		return ERR_PTR(ret);
	}
	buffer->locked = true;

	exp_info.exp_name = sec_heap->name;
	exp_info.ops = &qcom_secure_heap_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto err_unlock;
	}

	ret = mem_buf_register_secure_dmabuf(dmabuf, dest_vmid, dest_perm);
	if (ret) {
		dma_buf_put(dmabuf);
		return ERR_PTR(ret);
	}

	return dmabuf;

err_unlock:
	{
		u32 lock_vmid = dest_vmid;
		int hlos_vmid = VMID_HLOS;
		int hlos_perm = PERM_READ | PERM_WRITE | PERM_EXEC;

		if (!hyp_assign_table(&buffer->sg_table, &lock_vmid, 1,
				      &hlos_vmid, &hlos_perm, 1))
			free_sg_pages(&buffer->sg_table);
	}
	sg_free_table(&buffer->sg_table);
	kfree(buffer);
	return ERR_PTR(ret);
}

static const struct dma_heap_ops qcom_secure_heap_ops = {
	.allocate = qcom_secure_heap_allocate,
};

static int __init qcom_secure_heap_init(void)
{
	struct dma_heap_export_info exp_info;
	int i, ret;

	secure_heap_pdev = platform_device_register_simple("qcom-secure-heap",
							   -1, NULL, 0);
	if (IS_ERR(secure_heap_pdev))
		return PTR_ERR(secure_heap_pdev);

	ret = dma_coerce_mask_and_coherent(&secure_heap_pdev->dev,
					   DMA_BIT_MASK(64));
	if (ret)
		goto err_unreg_pdev;

	for (i = 0; i < ARRAY_SIZE(qcom_secure_heaps); i++) {
		exp_info.name = qcom_secure_heaps[i].name;
		exp_info.ops = &qcom_secure_heap_ops;
		exp_info.priv = &qcom_secure_heaps[i];

		qcom_secure_heaps[i].heap = dma_heap_add(&exp_info);
		if (IS_ERR(qcom_secure_heaps[i].heap)) {
			ret = PTR_ERR(qcom_secure_heaps[i].heap);
			pr_err("qcom-secure-heap: failed to add %s: %d\n",
			       exp_info.name, ret);
			goto err_unreg_pdev;
		}
		pr_info("qcom-secure-heap: registered '%s' (vmid=%s)\n",
			exp_info.name,
			msm_secure_vmid_to_string(qcom_secure_heaps[i].vmid));
	}

	return 0;

err_unreg_pdev:
	platform_device_unregister(secure_heap_pdev);
	secure_heap_pdev = NULL;
	return ret;
}
module_init(qcom_secure_heap_init);

MODULE_DESCRIPTION("Qualcomm Secure DMA-BUF Heaps");
MODULE_LICENSE("GPL");
