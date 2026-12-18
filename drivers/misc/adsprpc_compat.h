/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Vendor adsprpc compatibility ABI.
 *
 * The vendor sensor userspace (sscrpcd + libadsprpc.so) speaks the
 * downstream adsprpc UAPI.  The definitions below mirror the LP64 layout
 * of that ABI; every name is prefixed to avoid clashes with the upstream
 * fastrpc UAPI in <uapi/misc/fastrpc.h>.
 */
#ifndef ADSPRPC_COMPAT_H
#define ADSPRPC_COMPAT_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct adsp_remote_buf {
	__u64 pv;
	__u64 len;
};

struct adsp_remote_dma_handle {
	__s32 fd;
	__u32 offset;
};

union adsp_remote_arg {
	struct adsp_remote_buf buf;
	struct adsp_remote_dma_handle dma;
	__u32 h;
};

struct adsp_ioctl_invoke {
	__u32 handle;
	__u32 sc;
	__u64 pra;
};

struct adsp_ioctl_invoke_fd {
	struct adsp_ioctl_invoke inv;
	__u64 fds;
};

struct adsp_ioctl_invoke_attrs {
	struct adsp_ioctl_invoke inv;
	__u64 fds;
	__u64 attrs;
};

struct adsp_ioctl_invoke_crc {
	struct adsp_ioctl_invoke inv;
	__u64 fds;
	__u64 attrs;
	__u64 crc;
};

struct adsp_ioctl_init {
	__u32 flags;
	__u64 file;
	__u32 filelen;
	__s32 filefd;
	__u64 mem;
	__u32 memlen;
	__s32 memfd;
};

struct adsp_ioctl_init_attrs {
	struct adsp_ioctl_init init;
	__s32 attrs;
	__u32 siglen;
};

struct adsp_ioctl_mmap {
	__s32 fd;
	__u32 flags;
	__u64 vaddrin;
	__u64 size;
	__u64 vaddrout;
};

struct adsp_ioctl_mmap_64 {
	__s32 fd;
	__u32 flags;
	__u64 vaddrin;
	__u64 size;
	__u64 vaddrout;
};

struct adsp_ioctl_munmap {
	__u64 vaddrout;
	__u64 size;
};

struct adsp_ioctl_munmap_64 {
	__u64 vaddrout;
	__u64 size;
};

struct adsp_ioctl_munmap_fd {
	__s32 fd;
	__u32 flags;
	__u64 va;
	__s64 len;
};

struct adsp_ioctl_perf {
	__u64 data;
	__u32 numkeys;
	__u64 keys;
};

struct adsp_ctrl_latency {
	__u32 enable;
	__u32 latency;
};

struct adsp_ctrl_kalloc {
	__u32 kalloc_support;
};

struct adsp_ctrl_wakelock {
	__u32 enable;
};

struct adsp_ctrl_pm {
	__u32 timeout;
};

struct adsp_ioctl_control {
	__u32 req;
	union {
		struct adsp_ctrl_latency lp;
		struct adsp_ctrl_kalloc kalloc;
		struct adsp_ctrl_wakelock wp;
		struct adsp_ctrl_pm pm;
	};
};

#define ADSPRPC_MAX_DSP_ATTRIBUTES	7

struct adsp_ioctl_dsp_capabilities {
	__u32 domain;
	__u32 dsp_attributes[ADSPRPC_MAX_DSP_ATTRIBUTES];
};

/* Init flags (struct adsp_ioctl_init.flags) */
#define ADSPRPC_INIT_ATTACH		0
#define ADSPRPC_INIT_CREATE		1
#define ADSPRPC_INIT_CREATE_STATIC	2
#define ADSPRPC_INIT_ATTACH_SENSORS	3

/* Modes passed by value as the SETMODE ioctl argument */
#define ADSPRPC_MODE_PARALLEL	0
#define ADSPRPC_MODE_SERIAL	1
#define ADSPRPC_MODE_PROFILE	2
#define ADSPRPC_MODE_SESSION	4

/* CONTROL requests (struct adsp_ioctl_control.req) */
#define ADSPRPC_CONTROL_LATENCY		1
#define ADSPRPC_CONTROL_SMMU		2
#define ADSPRPC_CONTROL_KALLOC		3
#define ADSPRPC_CONTROL_WAKELOCK	4
#define ADSPRPC_CONTROL_PM		5
#define ADSPRPC_CONTROL_DSPPROCESS_CLEAN	6

#define ADSPRPC_IOC_INVOKE		_IOWR('R', 1, struct adsp_ioctl_invoke)
#define ADSPRPC_IOC_MMAP		_IOWR('R', 2, struct adsp_ioctl_mmap)
#define ADSPRPC_IOC_MUNMAP		_IOWR('R', 3, struct adsp_ioctl_munmap)
#define ADSPRPC_IOC_INVOKE_FD		_IOWR('R', 4, struct adsp_ioctl_invoke_fd)
#define ADSPRPC_IOC_SETMODE		_IOWR('R', 5, __u32)
#define ADSPRPC_IOC_INIT		_IOWR('R', 6, struct adsp_ioctl_init)
#define ADSPRPC_IOC_INVOKE_ATTRS		_IOWR('R', 7, struct adsp_ioctl_invoke_attrs)
#define ADSPRPC_IOC_GETINFO		_IOWR('R', 8, __u32)
#define ADSPRPC_IOC_GETPERF		_IOWR('R', 9, struct adsp_ioctl_perf)
#define ADSPRPC_IOC_INIT_ATTRS		_IOWR('R', 10, struct adsp_ioctl_init_attrs)
#define ADSPRPC_IOC_INVOKE_CRC		_IOWR('R', 11, struct adsp_ioctl_invoke_crc)
#define ADSPRPC_IOC_CONTROL		_IOWR('R', 12, struct adsp_ioctl_control)
#define ADSPRPC_IOC_MUNMAP_FD		_IOWR('R', 13, struct adsp_ioctl_munmap_fd)
#define ADSPRPC_IOC_MMAP_64		_IOWR('R', 14, struct adsp_ioctl_mmap_64)
#define ADSPRPC_IOC_MUNMAP_64		_IOWR('R', 15, struct adsp_ioctl_munmap_64)
#define ADSPRPC_IOC_GET_DSP_INFO	_IOWR('R', 16, struct adsp_ioctl_dsp_capabilities)

#endif /* ADSPRPC_COMPAT_H */
