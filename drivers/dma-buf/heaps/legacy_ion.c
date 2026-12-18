// SPDX-License-Identifier: GPL-2.0
/* HOS4 fd-return ION ABI backed by the board's real CMA pools. */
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

/* Legacy ION_IOC_FREE ioctl number (struct ion_handle_data { int handle; }) */
#define PIPA_ION_IOC_FREE	_IOWR('I', 1, int)
#define PIPA_ION_KNOWN_HEAPS_MASK	(BIT(19) | BIT(22) | BIT(25) | BIT(27))

static const struct ion_heap_data pipa_ion_heaps[] = {
	{ .name = "qsecom_ta", .heap_id = 19 },
	{ .name = "qsecom", .heap_id = 27 },
	{ .name = "system", .heap_id = 25 },
	{ .name = "adsp", .heap_id = 22 },
};

static long pipa_ion_alloc(void __user *argp)
{
	struct ion_allocation_data data;
	struct dma_heap *heap;
	const char *name = NULL;
	int fd, i;

	if (copy_from_user(&data, argp, sizeof(data)))
		return -EFAULT;
	if (!data.len || data.len > SIZE_MAX - PAGE_SIZE + 1 || data.unused ||
	    data.flags & ~1U)
		return -EINVAL;
	if (data.heap_id_mask & ~PIPA_ION_KNOWN_HEAPS_MASK)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(pipa_ion_heaps); i++) {
		if (data.heap_id_mask & BIT(pipa_ion_heaps[i].heap_id)) {
			u32 id = pipa_ion_heaps[i].heap_id;

			/*
			 * Map adsp (22) and system (25) heaps to dma-buf
			 * system/system-uncached based on ION cached flag (bit 0).
			 */
			if (id == 22 || id == 25)
				name = (data.flags & 1) ? "system" : "system-uncached";
			else
				name = pipa_ion_heaps[i].name;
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
	pr_info_ratelimited("pipa-ion: len=%llu mask=%#x flags=%#x fd=%d\n",
		data.len, data.heap_id_mask, data.flags, fd);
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
	case PIPA_ION_IOC_FREE:
		return 0;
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
