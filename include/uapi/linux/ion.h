/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_ION_H
#define _UAPI_LINUX_ION_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct ion_allocation_data {
        __u64 len;
        __u32 heap_id_mask;
        __u32 flags;
        __u32 fd;
        __u32 unused;
};

struct ion_heap_data {
        char name[32];
        __u32 type;
        __u32 heap_id;
        __u32 reserved0;
        __u32 reserved1;
        __u32 reserved2;
};

struct ion_heap_query {
        __u32 cnt;
        __u32 reserved0;
        __u64 heaps;
        __u32 reserved1;
        __u32 reserved2;
};

#define ION_IOC_ALLOC _IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_HEAP_QUERY _IOWR('I', 8, struct ion_heap_query)
#define ION_IOC_ABI_VERSION _IOR('I', 9, __u32)
#endif
