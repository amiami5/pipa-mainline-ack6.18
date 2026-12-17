// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal arm64 Android KGSL probe, without libc or an Android NDK.
 * Build: clang --target=aarch64-linux-gnu -fuse-ld=lld -nostdlib -static
 *        -fno-stack-protector -Wl,-e,_start -O2 pipa-kgsl-probe.c -o kgsl-probe
 * Queries identity, allocates/frees one page and creates/destroys a context.
 * Submits one CP_NOP IB and waits for its GPU timestamp. No protected memory.
 */
typedef unsigned long ulong;

static long syscall3(long nr, long a, long b, long c)
{
	register long x0 asm("x0") = a;
	register long x1 asm("x1") = b;
	register long x2 asm("x2") = c;
	register long x8 asm("x8") = nr;

	asm volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory", "cc");
	return x0;
}

static void print_value(const char *name, long value)
{
	char digits[2 * sizeof(ulong) + 3];
	ulong v = (ulong)value;
	unsigned int n = 0, len = 0;

	while (name[len])
		len++;
	syscall3(64, 1, (long)name, len);
	digits[n++] = '0';
	digits[n++] = 'x';
	for (int i = sizeof(v) * 2 - 1; i >= 0; i--)
		digits[n++] = "0123456789abcdef"[(v >> (i * 4)) & 15];
	digits[n++] = '\n';
	syscall3(64, 1, (long)digits, n);
}

static long map_shared(long fd, ulong length, ulong offset)
{
	register long x0 asm("x0") = 0;
	register long x1 asm("x1") = length;
	register long x2 asm("x2") = 3; /* PROT_READ | PROT_WRITE */
	register long x3 asm("x3") = 1; /* MAP_SHARED */
	register long x4 asm("x4") = fd;
	register long x5 asm("x5") = offset;
	register long x8 asm("x8") = 222;

	asm volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3),
		"r"(x4), "r"(x5), "r"(x8) : "memory", "cc");
	return x0;
}

static int submit_nop(long fd, unsigned int context)
{
	struct {
		unsigned int id, flags;
		ulong size, mmapsize, gpuaddr, pad[2];
	} alloc = {.size = 4096};
	struct { unsigned int id, pad; } free_id = {0};
	struct {
		ulong offset, gpuaddr, size;
		unsigned int flags, id;
	} ib = {.size = 8, .flags = 1}; /* KGSL_CMDLIST_IB */
	struct {
		ulong flags, cmdlist;
		unsigned int cmdsize, numcmds;
		ulong objlist;
		unsigned int objsize, numobjs;
		ulong synclist;
		unsigned int syncsize, numsyncs, context_id, timestamp;
	} cmd = {.cmdlist = (ulong)&ib, .cmdsize = sizeof(ib),
		 .numcmds = 1, .context_id = context};
	struct { unsigned int context, timestamp, timeout; } wait = {
		.context = context, .timeout = 3000};
	long addr, ret = syscall3(29, fd, 0xc0300934UL, (long)&alloc);
	int failed = 0;

	print_value("ib_alloc=", ret);
	if (ret)
		return 1;
	addr = map_shared(fd, alloc.mmapsize, (ulong)alloc.id << 12);
	print_value("ib_mmap=", addr < 0 ? addr : 0);
	if (addr < 0) {
		failed = 1;
		goto free;
	}
	/* cp_type7_packet(CP_NOP, 1): both odd-parity fields are zero. */
	((volatile unsigned int *)addr)[0] = 0x70100001;
	((volatile unsigned int *)addr)[1] = 0;
	asm volatile("dmb ishst" ::: "memory");
	ib.id = alloc.id;
	ib.gpuaddr = alloc.gpuaddr;
	ret = syscall3(29, fd, 0xc040094aUL, (long)&cmd);
	print_value("nop_submit=", ret);
	failed |= ret != 0;
	if (!ret) {
		wait.timestamp = cmd.timestamp;
		print_value("submitted_timestamp=", cmd.timestamp);
		ret = syscall3(29, fd, 0x400c0907UL, (long)&wait);
		print_value("timestamp_wait=", ret);
		failed |= ret != 0;
	}
	syscall3(215, addr, alloc.mmapsize, 0); /* munmap */
free:
	free_id.id = alloc.id;
	ret = syscall3(29, fd, 0xc0080935UL, (long)&free_id);
	print_value("ib_free=", ret);
	return failed || ret != 0;
}

void _start(void)
{
	/* Exact arm64 layouts of msm_kgsl.h's existing getproperty UAPI. */
	struct {
		unsigned int device_id, chip_id, mmu_enabled;
		ulong gmem_gpubaseaddr;
		unsigned int gpu_id;
		ulong gmem_sizebytes;
	} info = {0};
	struct {
		unsigned int type;
		void *value;
		ulong sizebytes;
	} prop = {1, &info, sizeof(info)};
	struct {
		unsigned int id, flags;
		ulong size, mmapsize, gpuaddr, pad[2];
	} alloc = {.size = 4096};
	struct { unsigned int id, pad; } free_id = {0};
	/* adreno_drawctxt_create requires PREAMBLE | NO_GMEM_ALLOC. */
	struct { unsigned int flags, id; } context = {.flags = 0x12};
	long fd = syscall3(56, -100, (long)"/dev/kgsl-3d0", 2);
	long ret;
	int failed = 0;

	print_value("open=", fd);
	if (fd < 0)
		goto fail;
	ret = syscall3(29, fd, 0xc0180902UL, (long)&prop);
	print_value("getproperty=", ret);
	if (!ret) {
		print_value("chip_id=", info.chip_id);
		print_value("gpu_id=", info.gpu_id);
		print_value("mmu_enabled=", info.mmu_enabled);
		print_value("gmem_size=", info.gmem_sizebytes);
	}
	failed |= ret != 0;
	ret = syscall3(29, fd, 0xc0300934UL, (long)&alloc);
	print_value("alloc=", ret);
	failed |= ret != 0;
	if (!ret) {
		print_value("allocation_size=", alloc.size);
		print_value("gpuaddr=", alloc.gpuaddr);
		free_id.id = alloc.id;
		ret = syscall3(29, fd, 0xc0080935UL, (long)&free_id);
		print_value("free=", ret);
		failed |= ret != 0;
	}
	ret = syscall3(29, fd, 0xc0080913UL, (long)&context);
	print_value("context_create=", ret);
	failed |= ret != 0;
	if (!ret) {
		failed |= submit_nop(fd, context.id);
		ret = syscall3(29, fd, 0x40040914UL, (long)&context.id);
		print_value("context_destroy=", ret);
		failed |= ret != 0;
	}
	syscall3(57, fd, 0, 0);
	syscall3(93, failed, 0, 0);
fail:
	syscall3(93, 1, 0, 0);
	__builtin_unreachable();
}
