/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PIPA_MEM_BUF_COMPAT_H
#define _LINUX_PIPA_MEM_BUF_COMPAT_H

#include <linux/dma-buf.h>

typedef int (*mem_buf_dma_buf_destructor)(void *dtor_data);

/* Ordinary pipa/HOS4 dma-bufs follow the downstream HLOS-owner path. */
bool mem_buf_dma_buf_exclusive_owner(struct dma_buf *dmabuf);
int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf, int **vmids,
				int **perms, int *nr_acl_entries);
int mem_buf_dma_buf_set_destructor(struct dma_buf *dmabuf,
				   mem_buf_dma_buf_destructor dtor,
				   void *dtor_data);

/* Internal registration for secure dma-buf heaps (VMID_CP_*). */
int mem_buf_register_secure_dmabuf(struct dma_buf *dmabuf, int vmid, int perm);
void mem_buf_unregister_secure_dmabuf(struct dma_buf *dmabuf);

#endif
