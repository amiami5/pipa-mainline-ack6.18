// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/list.h>
#include <linux/mem-buf.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

struct secure_dmabuf_entry {
	struct list_head list;
	struct dma_buf *dmabuf;
	int vmid;
	int perm;
	mem_buf_dma_buf_destructor dtor;
	void *dtor_data;
};

static DEFINE_SPINLOCK(secure_dmabuf_lock);
static LIST_HEAD(secure_dmabuf_list);

static struct secure_dmabuf_entry *find_entry_locked(struct dma_buf *dmabuf)
{
	struct secure_dmabuf_entry *entry;

	list_for_each_entry(entry, &secure_dmabuf_list, list) {
		if (entry->dmabuf == dmabuf)
			return entry;
	}
	return NULL;
}

int mem_buf_register_secure_dmabuf(struct dma_buf *dmabuf, int vmid, int perm)
{
	struct secure_dmabuf_entry *entry;
	unsigned long flags;

	if (!dmabuf)
		return -EINVAL;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;

	entry->dmabuf = dmabuf;
	entry->vmid = vmid;
	entry->perm = perm;

	spin_lock_irqsave(&secure_dmabuf_lock, flags);
	list_add(&entry->list, &secure_dmabuf_list);
	spin_unlock_irqrestore(&secure_dmabuf_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(mem_buf_register_secure_dmabuf);

void mem_buf_unregister_secure_dmabuf(struct dma_buf *dmabuf)
{
	struct secure_dmabuf_entry *entry;
	mem_buf_dma_buf_destructor dtor = NULL;
	void *dtor_data = NULL;
	unsigned long flags;

	spin_lock_irqsave(&secure_dmabuf_lock, flags);
	entry = find_entry_locked(dmabuf);
	if (entry) {
		list_del(&entry->list);
		dtor = entry->dtor;
		dtor_data = entry->dtor_data;
	}
	spin_unlock_irqrestore(&secure_dmabuf_lock, flags);

	if (dtor)
		dtor(dtor_data);
	kfree(entry);
}
EXPORT_SYMBOL_GPL(mem_buf_unregister_secure_dmabuf);

bool mem_buf_dma_buf_exclusive_owner(struct dma_buf *dmabuf)
{
	unsigned long flags;
	bool is_secure;

	if (!dmabuf)
		return false;

	spin_lock_irqsave(&secure_dmabuf_lock, flags);
	is_secure = (find_entry_locked(dmabuf) != NULL);
	spin_unlock_irqrestore(&secure_dmabuf_lock, flags);

	return !is_secure;
}
EXPORT_SYMBOL_GPL(mem_buf_dma_buf_exclusive_owner);

int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf, int **vmids,
				int **perms, int *nr_acl_entries)
{
	struct secure_dmabuf_entry *entry;
	unsigned long flags;
	int vmid, perm;
	int *v, *p;

	if (!dmabuf || !vmids || !perms || !nr_acl_entries)
		return -EINVAL;

	spin_lock_irqsave(&secure_dmabuf_lock, flags);
	entry = find_entry_locked(dmabuf);
	if (entry) {
		vmid = entry->vmid;
		perm = entry->perm;
	}
	spin_unlock_irqrestore(&secure_dmabuf_lock, flags);

	if (!entry)
		return -EOPNOTSUPP;

	v = kcalloc(1, sizeof(*v), GFP_KERNEL);
	p = kcalloc(1, sizeof(*p), GFP_KERNEL);
	if (!v || !p) {
		kfree(v);
		kfree(p);
		return -ENOMEM;
	}

	v[0] = vmid;
	p[0] = perm;
	*vmids = v;
	*perms = p;
	*nr_acl_entries = 1;
	return 0;
}
EXPORT_SYMBOL_GPL(mem_buf_dma_buf_copy_vmperm);

int mem_buf_dma_buf_set_destructor(struct dma_buf *dmabuf,
				   mem_buf_dma_buf_destructor dtor,
				   void *dtor_data)
{
	struct secure_dmabuf_entry *entry;
	unsigned long flags;
	int ret = -EOPNOTSUPP;

	if (!dmabuf)
		return -EINVAL;

	spin_lock_irqsave(&secure_dmabuf_lock, flags);
	entry = find_entry_locked(dmabuf);
	if (entry) {
		entry->dtor = dtor;
		entry->dtor_data = dtor_data;
		ret = 0;
	}
	spin_unlock_irqrestore(&secure_dmabuf_lock, flags);

	return ret;
}
EXPORT_SYMBOL_GPL(mem_buf_dma_buf_set_destructor);
