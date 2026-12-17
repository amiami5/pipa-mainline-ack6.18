// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/mem-buf.h>

bool mem_buf_dma_buf_exclusive_owner(struct dma_buf *dmabuf)
{
	return dmabuf != NULL;
}
EXPORT_SYMBOL_GPL(mem_buf_dma_buf_exclusive_owner);

int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf, int **vmids,
				int **perms, int *nr_acl_entries)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(mem_buf_dma_buf_copy_vmperm);

int mem_buf_dma_buf_set_destructor(struct dma_buf *dmabuf,
				   mem_buf_dma_buf_destructor dtor,
				   void *dtor_data)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(mem_buf_dma_buf_set_destructor);
