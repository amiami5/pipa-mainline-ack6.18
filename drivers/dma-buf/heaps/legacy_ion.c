// SPDX-License-Identifier: GPL-2.0
/* HOS4 fd-return ION ABI backed by the board's real CMA and secure pools. */
#include <linux/compat.h>
#include <linux/dma-heap.h>
#include <linux/fdtable.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/uaccess.h>
#include <uapi/linux/ion.h>

/* Downstream msm_ion.h secure heap IDs and flags */
#define PIPA_ION_HEAP_CP_MM		8
#define PIPA_ION_HEAP_SECURE		9
#define PIPA_ION_HEAP_SECURE_DISPLAY	10
#define PIPA_ION_HEAP_QSECOM_TA		19
#define PIPA_ION_HEAP_ADSP		22
#define PIPA_ION_HEAP_SYSTEM		25
#define PIPA_ION_HEAP_QSECOM		27

#define PIPA_ION_FLAG_CACHED		BIT(0)
#define PIPA_ION_FLAG_POOL_FORCE_ALLOC	BIT(16)
#define PIPA_ION_FLAG_CP_TOUCH		BIT(17)
#define PIPA_ION_FLAG_CP_BITSTREAM	BIT(18)
#define PIPA_ION_FLAG_CP_PIXEL		BIT(19)
#define PIPA_ION_FLAG_CP_NON_PIXEL	BIT(20)
#define PIPA_ION_FLAG_CP_CAMERA		BIT(21)
#define PIPA_ION_FLAG_CP_HLOS		BIT(22)
#define PIPA_ION_FLAG_CP_SEC_DISPLAY	BIT(25)
#define PIPA_ION_FLAG_CP_APP		BIT(26)
#define PIPA_ION_FLAG_CP_CAMERA_PREVIEW	BIT(27)
#define PIPA_ION_FLAG_ALLOW_NON_CONTIG	BIT(28)
#define PIPA_ION_FLAG_SECURE		BIT(31)

#define PIPA_ION_SECURE_CP_MASK (PIPA_ION_FLAG_CP_TOUCH | \
				 PIPA_ION_FLAG_CP_BITSTREAM | \
				 PIPA_ION_FLAG_CP_PIXEL | \
				 PIPA_ION_FLAG_CP_NON_PIXEL | \
				 PIPA_ION_FLAG_CP_CAMERA | \
				 PIPA_ION_FLAG_CP_HLOS | \
				 PIPA_ION_FLAG_CP_SEC_DISPLAY | \
				 PIPA_ION_FLAG_CP_APP | \
				 PIPA_ION_FLAG_CP_CAMERA_PREVIEW)

#define PIPA_ION_SECURE_FLAGS_MASK (PIPA_ION_FLAG_CACHED | \
				    PIPA_ION_FLAG_POOL_FORCE_ALLOC | \
				    PIPA_ION_SECURE_CP_MASK | \
				    PIPA_ION_FLAG_ALLOW_NON_CONTIG | \
				    PIPA_ION_FLAG_SECURE)

#if IS_ENABLED(CONFIG_DMABUF_HEAPS_QCOM_SECURE)
#define PIPA_ION_SECURE_HEAPS_MASK (BIT(PIPA_ION_HEAP_CP_MM) | \
				    BIT(PIPA_ION_HEAP_SECURE) | \
				    BIT(PIPA_ION_HEAP_SECURE_DISPLAY))
#else
#define PIPA_ION_SECURE_HEAPS_MASK 0U
#endif

#define PIPA_ION_KNOWN_HEAPS_MASK (BIT(PIPA_ION_HEAP_QSECOM_TA) | \
				   BIT(PIPA_ION_HEAP_ADSP) | \
				   BIT(PIPA_ION_HEAP_SYSTEM) | \
				   BIT(PIPA_ION_HEAP_QSECOM) | \
				   PIPA_ION_SECURE_HEAPS_MASK)

/* Keep qsecom_ta (0) and qsecom (1) first to match pipa_ion_init(). */
static const struct ion_heap_data pipa_ion_heaps[] = {
	{ .name = "qsecom_ta", .heap_id = PIPA_ION_HEAP_QSECOM_TA },
	{ .name = "qsecom", .heap_id = PIPA_ION_HEAP_QSECOM },
	{ .name = "system", .heap_id = PIPA_ION_HEAP_SYSTEM },
	{ .name = "adsp", .heap_id = PIPA_ION_HEAP_ADSP },
#if IS_ENABLED(CONFIG_DMABUF_HEAPS_QCOM_SECURE)
	{ .name = "cp_mm", .heap_id = PIPA_ION_HEAP_CP_MM },
	{ .name = "secure_heap", .heap_id = PIPA_ION_HEAP_SECURE },
	{ .name = "secure_display", .heap_id = PIPA_ION_HEAP_SECURE_DISPLAY },
#endif
};

static const char *pipa_ion_select_secure_heap(u32 id, u32 flags)
{
	if (flags & PIPA_ION_FLAG_CP_BITSTREAM)
		return "qcom,secure-bitstream";
	if (flags & PIPA_ION_FLAG_CP_PIXEL)
		return "qcom,secure-pixel";
	if (flags & PIPA_ION_FLAG_CP_NON_PIXEL)
		return "qcom,secure-non-pixel";
	if (flags & PIPA_ION_FLAG_CP_APP)
		return "qcom,secure-app";
	if ((flags & PIPA_ION_FLAG_CP_SEC_DISPLAY) ||
	    id == PIPA_ION_HEAP_SECURE_DISPLAY)
		return "qcom,secure-display";
	return "qcom,secure-bitstream";
}

static long pipa_ion_alloc(void __user *argp)
{
	struct ion_allocation_data data;
	struct dma_heap *heap;
	const char *name = NULL;
	bool is_secure;
	int fd, i;

	if (copy_from_user(&data, argp, sizeof(data)))
		return -EFAULT;
	if (!data.len || data.len > SIZE_MAX - PAGE_SIZE + 1 || data.unused)
		return -EINVAL;
	if (data.heap_id_mask & ~PIPA_ION_KNOWN_HEAPS_MASK) {
		pr_info_ratelimited("pipa-ion: reject unknown heap mask=%#x flags=%#x len=%llu comm=%s\n",
			data.heap_id_mask, data.flags, data.len, current->comm);
		return -EINVAL;
	}

	is_secure = IS_ENABLED(CONFIG_DMABUF_HEAPS_QCOM_SECURE) &&
		    ((data.heap_id_mask & PIPA_ION_SECURE_HEAPS_MASK) ||
		     (data.flags & (PIPA_ION_FLAG_SECURE | PIPA_ION_SECURE_CP_MASK)));

	if (is_secure) {
		if (data.flags & ~PIPA_ION_SECURE_FLAGS_MASK) {
			pr_info_ratelimited("pipa-ion: reject secure flags=%#x mask=%#x len=%llu comm=%s\n",
				data.flags, data.heap_id_mask, data.len, current->comm);
			return -EINVAL;
		}
	} else {
		if (data.flags & ~PIPA_ION_FLAG_CACHED) {
			pr_info_ratelimited("pipa-ion: reject flags=%#x mask=%#x len=%llu comm=%s\n",
				data.flags, data.heap_id_mask, data.len, current->comm);
			return -EINVAL;
		}
	}

	for (i = 0; i < ARRAY_SIZE(pipa_ion_heaps); i++) {
		if (data.heap_id_mask & BIT(pipa_ion_heaps[i].heap_id)) {
			u32 id = pipa_ion_heaps[i].heap_id;

			if (is_secure) {
				name = pipa_ion_select_secure_heap(id, data.flags);
			} else if (id == PIPA_ION_HEAP_ADSP ||
				   id == PIPA_ION_HEAP_SYSTEM) {
				/*
				 * Map adsp (22) and system (25) heaps to dma-buf
				 * system/system-uncached based on ION cached flag.
				 * Force uncached for Widevine DRM service scratch
				 * buffers since QCE (1dfa000.crypto) is non-coherent.
				 */
				bool force_uncached =
					!strncmp(current->comm, "drm@1.", 6) ||
					!strncmp(current->group_leader->comm, "drm@1.", 6);
				name = ((data.flags & PIPA_ION_FLAG_CACHED) && !force_uncached) ?
				       "system" : "system-uncached";
			} else {
				name = pipa_ion_heaps[i].name;
			}
			break;
		}
	}
	if (!name)
		return -EINVAL;
	heap = dma_heap_find(name);
	if (!heap)
		return -ENODEV;
	fd = dma_heap_bufferfd_alloc(heap, PAGE_ALIGN(data.len), O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	pr_info_ratelimited("pipa-ion: heap=%s len=%llu mask=%#x flags=%#x fd=%d\n",
		name, data.len, data.heap_id_mask, data.flags, fd);
	if (fd < 0)
		return fd;
	data.fd = fd;
	if (copy_to_user(argp, &data, sizeof(data))) {
		close_fd(fd);
		return -EFAULT;
	}
	return 0;
}

static long pipa_ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	struct ion_heap_query query;
	u32 version = 3;

	switch (cmd) {
	case ION_IOC_ABI_VERSION:
		return copy_to_user(argp, &version, sizeof(version)) ? -EFAULT : 0;
	case ION_IOC_ALLOC:
		return pipa_ion_alloc(argp);
	case ION_IOC_HEAP_QUERY:
		if (copy_from_user(&query, argp, sizeof(query)))
			return -EFAULT;
		if (query.reserved0 || query.reserved1 || query.reserved2)
			return -EINVAL;
		if (query.heaps) {
			if (!query.cnt)
				return -EINVAL;
			query.cnt = min_t(u32, query.cnt, ARRAY_SIZE(pipa_ion_heaps));
			if (copy_to_user(u64_to_user_ptr(query.heaps), pipa_ion_heaps,
				query.cnt * sizeof(pipa_ion_heaps[0])))
				return -EFAULT;
		} else {
			query.cnt = ARRAY_SIZE(pipa_ion_heaps);
		}
		return copy_to_user(argp, &query, sizeof(query)) ? -EFAULT : 0;
	default:
		pr_info_ratelimited("pipa-ion: unsupported ioctl=%#x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations pipa_ion_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = pipa_ion_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice pipa_ion_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &pipa_ion_fops,
	.mode = 0660,
};

static int __init pipa_ion_init(void)
{
	static const char * const properties[] = { "qseecom_ta_mem", "qseecom_mem" };
	struct device_node *np, *mem;
	struct reserved_mem *rmem;
	struct dma_heap *heap;
	int i, ret = 0;

	if (!of_machine_is_compatible("xiaomi,pipa"))
		return -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "qcom,qseecom");
	if (!np)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(properties); i++) {
		mem = of_parse_phandle(np, properties[i], 0);
		rmem = mem ? of_reserved_mem_lookup(mem) : NULL;
		of_node_put(mem);
		if (!rmem || !rmem->priv) {
			ret = -ENODEV;
			break;
		}
		heap = dma_heap_add_cma(rmem->priv, pipa_ion_heaps[i].name);
		if (IS_ERR(heap)) {
			ret = PTR_ERR(heap);
			break;
		}
	}
	of_node_put(np);
	if (ret)
		return ret;
	ret = misc_register(&pipa_ion_device);
	pr_info("pipa-ion: CMA-backed fd ABI registration ret=%d\n", ret);
	return ret;
}
device_initcall(pipa_ion_init);
MODULE_LICENSE("GPL");
