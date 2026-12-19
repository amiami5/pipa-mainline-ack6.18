// SPDX-License-Identifier: GPL-2.0
/* Time successful DMA_HEAP_IOCTL_ALLOC calls, excluding close and mapping. */
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static long long now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

int main(void)
{
	static const char * const heaps[] = { "system", "system-uncached" };
	static const unsigned int sizes[] = { 4096, 65536, 1048576 };
	static const int counts[] = { 4, 16, 4 };
	int fd[2], buffers[24], i, j, k, round, n;
	long long start, elapsed;
	char path[64];

	for (i = 0; i < 2; i++) {
		snprintf(path, sizeof(path), "/dev/dma_heap/%s", heaps[i]);
		fd[i] = open(path, O_RDONLY | O_CLOEXEC);
		if (fd[i] < 0) {
			perror(path);
			return 1;
		}
	}
	puts("round,heap,bytes,index,ns");
	for (round = -12; round < 180; round++) {
		int heap = (round + 12) % 2;

		n = 0;
		for (i = 0; i < 3; i++) {
			k = (i + round + 12) % 3;
			for (j = 0; j < counts[k]; j++) {
				struct dma_heap_allocation_data req = {
					.len = sizes[k],
					.fd_flags = O_RDWR | O_CLOEXEC,
				};

				start = now_ns();
				if (ioctl(fd[heap], DMA_HEAP_IOCTL_ALLOC, &req)) {
					perror("DMA_HEAP_IOCTL_ALLOC");
					return 1;
				}
				elapsed = now_ns() - start;
				buffers[n++] = req.fd;
				if (round >= 0)
					printf("%d,%s,%u,%d,%lld\n", round, heaps[heap],
					       sizes[k], j, elapsed);
			}
		}
		while (n)
			close(buffers[--n]);
		usleep(150000);
	}
	close(fd[0]);
	close(fd[1]);
	return 0;
}
