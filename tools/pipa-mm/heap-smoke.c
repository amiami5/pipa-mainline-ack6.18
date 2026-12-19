// SPDX-License-Identifier: GPL-2.0
/* Non-root DMA-BUF allocation and zero-fill check for both Pipa system heaps. */
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static int check_buffer(int heap, size_t len)
{
	struct dma_heap_allocation_data req = {
		.len = len,
		.fd_flags = O_RDWR | O_CLOEXEC,
	};
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };
	unsigned char *buf;
	size_t i;
	int ret = 1;

	if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &req)) {
		perror("DMA_HEAP_IOCTL_ALLOC");
		return 1;
	}
	buf = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, req.fd, 0);
	if (buf == MAP_FAILED) {
		perror("mmap");
		goto out;
	}
	if (ioctl(req.fd, DMA_BUF_IOCTL_SYNC, &sync)) {
		perror("DMA_BUF_SYNC_START");
		goto unmap;
	}
	for (i = 0; i < len && !buf[i]; i++)
		;
	if (i != len) {
		fprintf(stderr, "nonzero byte at offset %zu of %zu\n", i, len);
	} else {
		memset(buf, 0xa5, len);
		ret = 0;
	}
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
	if (ioctl(req.fd, DMA_BUF_IOCTL_SYNC, &sync)) {
		perror("DMA_BUF_SYNC_END");
		ret = 1;
	}
unmap:
	munmap(buf, len);
out:
	close(req.fd);
	return ret;
}

int main(void)
{
	static const char * const paths[] = { "/dev/dma_heap/system", "/dev/dma_heap/system-uncached" };
	const size_t sizes[] = { 4096, 65536, 1048576, 1048576 + 65536 + 4096 };
	unsigned int h, round, i;

	for (h = 0; h < ARRAY_SIZE(paths); h++) {
		int fd = open(paths[h], O_RDONLY | O_CLOEXEC);

		if (fd < 0) {
			perror(paths[h]);
			return 1;
		}
		for (round = 0; round < 8; round++) {
			for (i = 0; i < ARRAY_SIZE(sizes); i++) {
				if (check_buffer(fd, sizes[i])) {
					close(fd);
					return 1;
				}
			}
			/* Allow the 100 ms refill window to elapse. */
			usleep(150000);
		}
		close(fd);
		printf("%s: 32 allocations and zero-fill checks passed\n", paths[h]);
	}
	return 0;
}
