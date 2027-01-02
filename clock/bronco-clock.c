// SPDX-License-Identifier: Apache-2.0
/*
 * bronco-clock: keep the date while the phone is off.
 *
 * The clock in the PMIC cannot be set. It counts seconds since the PMIC first
 * got power, so Linux starts in 1970. Keep the difference to the real time in a
 * file, as the stock system does with its own service.
 *
 *   bronco-clock restore FILE   set the system clock from the counter and FILE
 *   bronco-clock watch FILE     write FILE whenever somebody sets the clock
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define COUNTER		"/sys/class/rtc/rtc0/since_epoch"
/* The counter has whole seconds. Smaller differences are not worth a write. */
#define TOLERANCE	2

struct saved {
	int64_t offset;		/* real time minus counter */
	int64_t counter;	/* when it was saved */
};

static int fail(const char *what)
{
	fprintf(stderr, "bronco-clock: %s: %s\n", what, strerror(errno));
	return -1;
}

static int read_text(const char *path, char *text, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, text, size - 1);
	close(fd);
	if (n < 0)
		return -1;
	text[n] = 0;
	return 0;
}

static int read_counter(int64_t *counter)
{
	char text[32], end;

	if (read_text(COUNTER, text, sizeof(text)))
		return fail(COUNTER);
	if (sscanf(text, "%" SCNd64 "%c", counter, &end) != 2 || end != '\n' || *counter < 0) {
		errno = EINVAL;
		return fail(COUNTER);
	}
	return 0;
}

static int load(const char *path, struct saved *s)
{
	char text[64], end;

	if (read_text(path, text, sizeof(text)))
		return -1;
	if (sscanf(text, "%" SCNd64 " %" SCNd64 "%c", &s->offset, &s->counter, &end) != 3 ||
	    end != '\n' || s->counter < 0 || s->offset <= 0 || s->offset > UINT32_MAX) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

/* The file is always either the old or the new one, also when power is lost. */
static int store(const char *path, const struct saved *s)
{
	char tmp[PATH_MAX], dir[PATH_MAX], text[64];
	int fd, n, ok;

	if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return fail(path);
	}
	n = snprintf(text, sizeof(text), "%" PRId64 " %" PRId64 "\n", s->offset, s->counter);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return fail(tmp);
	ok = write(fd, text, n) == n && !fsync(fd);
	close(fd);
	if (!ok || rename(tmp, path))
		return fail(tmp);
	strcpy(dir, path);
	fd = open(dirname(dir), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return fail(path);
	ok = !fsync(fd);
	close(fd);
	return ok ? 0 : fail(path);
}

static int restore(const char *path)
{
	struct timespec now = { 0 };
	struct saved s;
	int64_t counter;

	if (load(path, &s)) {
		if (errno == ENOENT)
			return 0;	/* new installation */
		return fail(path);
	}
	if (read_counter(&counter))
		return -1;
	/*
	 * An empty battery starts the counter again. The last known time is then
	 * the best guess until the network has a better one.
	 */
	now.tv_sec = s.offset + (counter < s.counter ? s.counter : counter);
	if (clock_settime(CLOCK_REALTIME, &now))
		return fail("set the clock");
	return 0;
}

static void save_if_changed(const char *path, struct saved *s)
{
	struct saved now;

	if (read_counter(&now.counter))
		return;
	now.offset = time(NULL) - now.counter;
	/* Still the counter's own time: nobody has set the clock yet. */
	if (llabs(now.offset) <= TOLERANCE)
		return;
	/* Resuming from sleep also ends the wait in watch(). */
	if (now.counter >= s->counter && llabs(now.offset - s->offset) < TOLERANCE)
		return;
	if (!store(path, &now))
		*s = now;
}

static int watch(const char *path)
{
	const struct itimerspec never = { .it_value.tv_sec = INT32_MAX * 2LL };
	struct saved s = { 0 };
	uint64_t ticks;
	int fd;

	if (load(path, &s) && errno != ENOENT)
		fail(path);
	fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
	if (fd < 0)
		return fail("timer");
	for (;;) {
		/* Armed first, so that no change gets lost in between. */
		if (timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &never, NULL) &&
		    errno != ECANCELED)
			return fail("timer");
		save_if_changed(path, &s);
		if (read(fd, &ticks, sizeof(ticks)) >= 0)
			return 0;	/* the year 2106 */
		if (errno != ECANCELED && errno != EINTR)
			return fail("timer");
	}
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "restore"))
		return restore(argv[2]) ? 1 : 0;
	if (argc == 3 && !strcmp(argv[1], "watch"))
		return watch(argv[2]) ? 1 : 0;
	fprintf(stderr, "usage: bronco-clock restore|watch FILE\n");
	return 2;
}
