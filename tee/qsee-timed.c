// SPDX-License-Identifier: Apache-2.0
/*
 * qsee-timed: tell the secure world (QSEE) the time.
 *
 * The key service of the secure world asks Linux for the time and makes no
 * keys without this. Replaces the time part of Qualcomm's qseecomd; the parts
 * for files and RPMB are left out on purpose, as nothing needs them so far.
 *
 * Needs /dev/qseecom and its heap from our kernel, with 0xb in
 * listener_allowlist.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#define log_error(...) __android_log_print(ANDROID_LOG_ERROR, "qsee-timed", __VA_ARGS__)
#else
#define log_error(...) fprintf(stderr, "qsee-timed: " __VA_ARGS__)
#endif

#define LISTENER_TIME	0xb
#define BUF_SIZE	0x5000

struct register_req {
	uint32_t id;
	int32_t fd;
	uint64_t base;
	uint32_t size, pad;
};

#define REGISTER	_IOWR(0x97, 1, struct register_req)
#define RECEIVE		_IO(0x97, 5)
#define RESPOND		_IO(0x97, 6)

/* Requests: one word. Answers repeat it. */
#define ASK_SECONDS	0x302
#define ASK_TM		0x303
#define ASK_MS		0x304
#define ASK_TIMESPEC	0x305

static void answer(uint32_t *buf)
{
	uint32_t out[11] = { buf[0] };
	struct timespec now;
	struct tm tm;
	uint64_t ms;

	clock_gettime(CLOCK_REALTIME, &now);
	switch (buf[0]) {
	case ASK_SECONDS:	/* seconds, 0 */
		out[1] = now.tv_sec;
		break;
	case ASK_TM:		/* nine fields of struct tm, result */
		gmtime_r(&now.tv_sec, &tm);
		out[1] = tm.tm_sec;
		out[2] = tm.tm_min;
		out[3] = tm.tm_hour;
		out[4] = tm.tm_mday;
		out[5] = tm.tm_mon;
		out[6] = tm.tm_year;
		out[7] = tm.tm_wday;
		out[8] = tm.tm_yday;
		out[9] = tm.tm_isdst;
		break;
	case ASK_MS:		/* 64 bits, not aligned */
		ms = now.tv_sec * 1000ull + now.tv_nsec / 1000000;
		memcpy(&out[1], &ms, sizeof(ms));
		break;
	case ASK_TIMESPEC:		/* seconds, nanoseconds, result */
		out[1] = now.tv_sec;
		out[2] = now.tv_nsec;
		break;
	default:
		log_error("unknown time request\n");
		out[1] = -1;
	}
	memcpy(buf, out, sizeof(out));
}

static int fail(const char *what)
{
	log_error("%s: %s\n", what, strerror(errno));
	return 1;
}

int main(void)
{
	struct dma_heap_allocation_data mem = {
		.len = BUF_SIZE, .fd_flags = O_RDWR | O_CLOEXEC,
	};
	struct register_req reg = { .id = LISTENER_TIME, .size = BUF_SIZE };
	uint32_t *buf;
	int dev, heap;

	dev = open("/dev/qseecom", O_RDWR | O_CLOEXEC);
	if (dev < 0)
		return fail("/dev/qseecom");
	heap = open("/dev/dma_heap/qcom,qseecom", O_RDONLY | O_CLOEXEC);
	if (heap < 0)
		return fail("heap");
	if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &mem))
		return fail("allocate");
	close(heap);
	buf = mmap(NULL, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mem.fd, 0);
	if (buf == MAP_FAILED)
		return fail("map");
	reg.fd = mem.fd;
	reg.base = (uintptr_t)buf;
	if (ioctl(dev, REGISTER, &reg))
		return fail("register");
#ifdef __ANDROID__
	/* The stock key services wait for this. */
	if (__system_property_set("vendor.sys.listeners.registered", "true"))
		log_error("failed to publish listener readiness\n");
	else
		__android_log_write(ANDROID_LOG_INFO, "qsee-timed", "time listener ready");
#endif
	for (;;) {
		if (ioctl(dev, RECEIVE)) {
			if (errno == EINTR)
				continue;
			return fail("receive");
		}
		answer(buf);
		if (ioctl(dev, RESPOND))
			return fail("respond");
	}
}
