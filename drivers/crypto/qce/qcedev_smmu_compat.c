// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal /dev/qce SMMU buffer-mapping compatibility driver for Widevine
 * OEMCrypto (libcpion.so).
 *
 * Exposes QCEDEV_IOCTL_MAP_BUF_REQ and QCEDEV_IOCTL_UNMAP_BUF_REQ so that
 * libcpion.so can map secure (VMID_CP_BITSTREAM) and non-secure dma-buf fds
 * into the Qualcomm Crypto Engine (QCE) SMMU context banks and pass the
 * resulting IOVA to the Widevine TrustZone application.
 */

#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/list.h>
#include <linux/mem-buf.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define QCEDEV_MAX_BUFFERS		16
#define QCEDEV_IOC_MAGIC		0x87

struct qcedev_map_buf_req {
	s32 fd[QCEDEV_MAX_BUFFERS];
	u32 num_fds;
	u32 fd_size[QCEDEV_MAX_BUFFERS];
	u32 fd_offset[QCEDEV_MAX_BUFFERS];
	u64 buf_vaddr[QCEDEV_MAX_BUFFERS];
};

struct qcedev_unmap_buf_req {
	s32 fd[QCEDEV_MAX_BUFFERS];
	u32 num_fds;
};

#define QCEDEV_IOCTL_MAP_BUF_REQ \
	_IOWR(QCEDEV_IOC_MAGIC, 10, struct qcedev_map_buf_req)
#define QCEDEV_IOCTL_UNMAP_BUF_REQ \
	_IOWR(QCEDEV_IOC_MAGIC, 11, struct qcedev_unmap_buf_req)

struct qce_mapped_buf {
	struct list_head list;
	struct list_head ns_list;
	int fd;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct device *dev;
	dma_addr_t iova;
	size_t mapped_len;
	unsigned int ref_count;
	bool is_secure;
	bool needs_sync;
};

struct qce_file_ctx {
	struct mutex lock;
	struct list_head mapped_bufs;
};

struct qce_smmu_compat_dev {
	struct device *sec_dev;
	struct device *ns_dev;
	struct miscdevice miscdev;
};

static struct qce_smmu_compat_dev *g_qce_dev;
static DEFINE_MUTEX(g_ns_bufs_lock);
static LIST_HEAD(g_ns_bufs);

void pipa_qce_sync_ns_bufs(bool to_device);

void pipa_qce_sync_ns_bufs(bool to_device)
{
	struct qce_mapped_buf *entry;

	mutex_lock(&g_ns_bufs_lock);
	list_for_each_entry(entry, &g_ns_bufs, ns_list) {
		if (to_device)
			dma_sync_sgtable_for_device(entry->dev, entry->sgt,
						    DMA_TO_DEVICE);
		else
			dma_sync_sgtable_for_cpu(entry->dev, entry->sgt,
						 DMA_FROM_DEVICE);
	}
	mutex_unlock(&g_ns_bufs_lock);
}
EXPORT_SYMBOL_GPL(pipa_qce_sync_ns_bufs);

static void qce_unmap_entry(struct qce_mapped_buf *entry)
{
	if (entry->needs_sync) {
		mutex_lock(&g_ns_bufs_lock);
		list_del(&entry->ns_list);
		mutex_unlock(&g_ns_bufs_lock);
	}
	dma_buf_unmap_attachment(entry->attach, entry->sgt, DMA_BIDIRECTIONAL);
	dma_buf_detach(entry->dmabuf, entry->attach);
	dma_buf_put(entry->dmabuf);
	list_del(&entry->list);
	kfree(entry);
}

static int qce_map_one_fd(struct qce_file_ctx *fctx, int fd,
			  u32 offset, u32 size, u64 *out_vaddr)
{
	struct qce_mapped_buf *entry;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct device *target_dev;
	struct scatterlist *sg;
	size_t total_len = 0;
	dma_addr_t iova;
	bool is_secure;
	int i, ret;

	if (fd < 0)
		return -EINVAL;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	mutex_lock(&fctx->lock);
	list_for_each_entry(entry, &fctx->mapped_bufs, list) {
		if (entry->dmabuf == dmabuf) {
			if ((u64)offset + size > entry->mapped_len) {
				mutex_unlock(&fctx->lock);
				dma_buf_put(dmabuf);
				return -EINVAL;
			}
			entry->ref_count++;
			if (entry->needs_sync)
				dma_sync_sgtable_for_device(entry->dev,
							    entry->sgt,
							    DMA_TO_DEVICE);
			*out_vaddr = entry->iova + offset;
			mutex_unlock(&fctx->lock);
			dma_buf_put(dmabuf);
			return 0;
		}
	}
	mutex_unlock(&fctx->lock);

	is_secure = !mem_buf_dma_buf_exclusive_owner(dmabuf);
	target_dev = is_secure ? g_qce_dev->sec_dev :
				 (g_qce_dev->ns_dev ?: g_qce_dev->sec_dev);

	attach = dma_buf_attach(dmabuf, target_dev);
	if (IS_ERR(attach)) {
		ret = PTR_ERR(attach);
		pr_err("pipa-qce: dma_buf_attach failed fd=%d secure=%d ret=%d\n",
		       fd, is_secure, ret);
		dma_buf_put(dmabuf);
		return ret;
	}

	sgt = dma_buf_map_attachment(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		pr_err("pipa-qce: dma_buf_map_attachment failed fd=%d secure=%d ret=%d\n",
		       fd, is_secure, ret);
		dma_buf_detach(dmabuf, attach);
		dma_buf_put(dmabuf);
		return ret;
	}

	if (!sgt->sgl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	iova = sg_dma_address(sgt->sgl);
	for_each_sgtable_dma_sg(sgt, sg, i)
		total_len += sg_dma_len(sg);

	if ((u64)offset + size > total_len) {
		pr_err("pipa-qce: mapped size mismatch fd=%d mapped=%zu req=%u+%u\n",
		       fd, total_len, offset, size);
		ret = -EINVAL;
		goto err_unmap;
	}

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	entry->fd = fd;
	entry->dmabuf = dmabuf;
	entry->attach = attach;
	entry->sgt = sgt;
	entry->dev = target_dev;
	entry->iova = iova;
	entry->mapped_len = total_len;
	entry->ref_count = 1;
	entry->is_secure = is_secure;
	entry->needs_sync = !is_secure &&
			    (!dmabuf->exp_name ||
			     strcmp(dmabuf->exp_name, "system-uncached") != 0);
	INIT_LIST_HEAD(&entry->ns_list);

	mutex_lock(&fctx->lock);
	list_add_tail(&entry->list, &fctx->mapped_bufs);
	mutex_unlock(&fctx->lock);

	if (entry->needs_sync) {
		mutex_lock(&g_ns_bufs_lock);
		list_add_tail(&entry->ns_list, &g_ns_bufs);
		mutex_unlock(&g_ns_bufs_lock);
	}

	*out_vaddr = iova + offset;
	pr_debug("pipa-qce: mapped fd=%d secure=%d size=%u offset=%u iova=%#llx\n",
		 fd, is_secure, size, offset, *out_vaddr);
	return 0;

err_unmap:
	dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
	dma_buf_detach(dmabuf, attach);
	dma_buf_put(dmabuf);
	return ret;
}

static int qce_unmap_one_fd(struct qce_file_ctx *fctx, int fd)
{
	struct qce_mapped_buf *entry, *tmp;
	struct dma_buf *dmabuf = NULL;
	int ret = -ENOENT;

	if (fd >= 0) {
		dmabuf = dma_buf_get(fd);
		if (IS_ERR(dmabuf))
			dmabuf = NULL;
	}

	mutex_lock(&fctx->lock);
	list_for_each_entry_safe(entry, tmp, &fctx->mapped_bufs, list) {
		if ((dmabuf && entry->dmabuf == dmabuf) ||
		    (!dmabuf && entry->fd == fd)) {
			if (entry->ref_count > 1)
				entry->ref_count--;
			else
				qce_unmap_entry(entry);
			ret = 0;
			break;
		}
	}
	mutex_unlock(&fctx->lock);

	if (dmabuf)
		dma_buf_put(dmabuf);

	return ret;
}

static int qce_compat_open(struct inode *inode, struct file *file)
{
	struct qce_file_ctx *fctx;

	fctx = kzalloc(sizeof(*fctx), GFP_KERNEL);
	if (!fctx)
		return -ENOMEM;

	mutex_init(&fctx->lock);
	INIT_LIST_HEAD(&fctx->mapped_bufs);
	file->private_data = fctx;
	return 0;
}

static int qce_compat_release(struct inode *inode, struct file *file)
{
	struct qce_file_ctx *fctx = file->private_data;
	struct qce_mapped_buf *entry, *tmp;

	if (!fctx)
		return 0;

	mutex_lock(&fctx->lock);
	list_for_each_entry_safe(entry, tmp, &fctx->mapped_bufs, list)
		qce_unmap_entry(entry);
	mutex_unlock(&fctx->lock);

	kfree(fctx);
	return 0;
}

static long qce_compat_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct qce_file_ctx *fctx = file->private_data;
	void __user *argp = (void __user *)arg;
	unsigned int i;
	int ret = 0;

	switch (cmd) {
	case QCEDEV_IOCTL_MAP_BUF_REQ: {
		struct qcedev_map_buf_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		if (req.num_fds > QCEDEV_MAX_BUFFERS)
			return -EINVAL;

		for (i = 0; i < req.num_fds; i++) {
			ret = qce_map_one_fd(fctx, req.fd[i], req.fd_offset[i],
					     req.fd_size[i], &req.buf_vaddr[i]);
			if (ret) {
				while (i--)
					qce_unmap_one_fd(fctx, req.fd[i]);
				return ret;
			}
		}

		if (copy_to_user(argp, &req, sizeof(req))) {
			for (i = 0; i < req.num_fds; i++)
				qce_unmap_one_fd(fctx, req.fd[i]);
			return -EFAULT;
		}
		return 0;
	}
	case QCEDEV_IOCTL_UNMAP_BUF_REQ: {
		struct qcedev_unmap_buf_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		if (req.num_fds > QCEDEV_MAX_BUFFERS)
			return -EINVAL;

		for (i = 0; i < req.num_fds; i++) {
			ret = qce_unmap_one_fd(fctx, req.fd[i]);
			if (ret)
				return ret;
		}
		return 0;
	}
	default:
		pr_info_ratelimited("pipa-qce: unsupported ioctl=%#x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations qce_compat_fops = {
	.owner = THIS_MODULE,
	.open = qce_compat_open,
	.release = qce_compat_release,
	.unlocked_ioctl = qce_compat_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int qce_smmu_compat_probe(struct platform_device *pdev)
{
	struct qce_smmu_compat_dev *qdev;
	struct device_node *ns_np;
	struct platform_device *ns_pdev;
	int ret;

	qdev = devm_kzalloc(&pdev->dev, sizeof(*qdev), GFP_KERNEL);
	if (!qdev)
		return -ENOMEM;

	qdev->sec_dev = &pdev->dev;
	ret = dma_set_mask_and_coherent(qdev->sec_dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	dma_set_max_seg_size(qdev->sec_dev, DMA_BIT_MASK(32));

	ns_np = of_parse_phandle(pdev->dev.of_node, "qcom,crypto-ns-dev", 0);
	if (ns_np) {
		ns_pdev = of_find_device_by_node(ns_np);
		of_node_put(ns_np);
		if (ns_pdev) {
			qdev->ns_dev = &ns_pdev->dev;
			dma_set_max_seg_size(qdev->ns_dev, DMA_BIT_MASK(32));
		}
	}

	qdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	qdev->miscdev.name = "qce";
	qdev->miscdev.fops = &qce_compat_fops;
	qdev->miscdev.mode = 0660;

	ret = misc_register(&qdev->miscdev);
	if (ret) {
		if (qdev->ns_dev)
			put_device(qdev->ns_dev);
		return ret;
	}

	g_qce_dev = qdev;
	platform_set_drvdata(pdev, qdev);
	dev_info(&pdev->dev, "pipa-qce: /dev/qce SMMU compat ready (ns_dev=%s)\n",
		 qdev->ns_dev ? dev_name(qdev->ns_dev) : "fallback");
	return 0;
}

static void qce_smmu_compat_remove(struct platform_device *pdev)
{
	struct qce_smmu_compat_dev *qdev = platform_get_drvdata(pdev);

	g_qce_dev = NULL;
	misc_deregister(&qdev->miscdev);
	if (qdev->ns_dev)
		put_device(qdev->ns_dev);
}

static const struct of_device_id qce_smmu_compat_of_match[] = {
	{ .compatible = "qcom,pipa-qcedev-smmu" },
	{ }
};
MODULE_DEVICE_TABLE(of, qce_smmu_compat_of_match);

static struct platform_driver qce_smmu_compat_driver = {
	.probe = qce_smmu_compat_probe,
	.remove = qce_smmu_compat_remove,
	.driver = {
		.name = "pipa-qcedev-smmu",
		.of_match_table = qce_smmu_compat_of_match,
	},
};
module_platform_driver(qce_smmu_compat_driver);

MODULE_DESCRIPTION("Pipa /dev/qce SMMU buffer-mapping compatibility driver");
MODULE_LICENSE("GPL");
