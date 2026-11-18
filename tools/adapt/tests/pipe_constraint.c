// SPDX-License-Identifier: GPL-2.0
/* Day-one controls and user opt-out tests; can also run as init in QEMU. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define STATE_IOCTL _IOR('P', 0x81, uint32_t)
#define USER_SET 1U
#define ALLOWED 2U

static const char *const controls[] = {
	"/proc/sys/fs/pipe-adaptive",
	"/proc/sys/fs/pipe-adaptive-min-pages",
	"/proc/sys/fs/pipe-adaptive-max-pages",
};
static int count, failures, observe, saved[3];

static void check(int ok, const char *name)
{
	printf("%s %d - %s\n", ok ? "ok" : "not ok", ++count, name);
	if (!ok)
		failures++;
}

static int read_control(int which)
{
	FILE *file = fopen(controls[which], "r");
	unsigned int value;
	int ok;

	if (!file)
		return -1;
	ok = fscanf(file, "%u", &value) == 1;
	fclose(file);
	return ok ? (int)value : -1;
}

static int write_control(int which, const char *value)
{
	int fd = open(controls[which], O_WRONLY);
	ssize_t done;

	if (fd < 0)
		return -1;
	done = write(fd, value, strlen(value));
	close(fd);
	return done == (ssize_t)strlen(value) ? 0 : -1;
}

static int write_number(int which, int value)
{
	char text[32];

	snprintf(text, sizeof(text), "%d", value);
	return write_control(which, text);
}

static int state_is(int fd, unsigned int expected)
{
	uint32_t state = ~0U;

	return ioctl(fd, STATE_IOCTL, &state) == 0 && state == expected;
}

static int new_pipe(int p[2])
{
	if (!pipe(p))
		return 1;
	check(0, "create test pipe");
	return 0;
}

static void rejected(int which, const char *value, const char *name)
{
	int before[3], after[3], i, ok;

	for (i = 0; i < 3; i++)
		before[i] = read_control(i);
	ok = write_control(which, value) == -1;
	for (i = 0; i < 3; i++) {
		after[i] = read_control(i);
		ok &= before[i] >= 0 && after[i] == before[i];
	}
	check(ok, name);
}

static void test_controls(void)
{
	check(write_number(0, 0) == 0 && read_control(0) == 0,
	      "disable adaptive controls");
	check(write_number(0, 1) == 0 && read_control(0) == 1,
	      "enable adaptive controls");
	check(write_number(1, 2) == 0 && write_number(2, 256) == 0,
	      "set valid capacity bounds");
	rejected(0, "2", "reject enabled=2 without changing settings");
	rejected(0, "-1", "reject negative enabled value");
	rejected(1, "0", "reject zero minimum");
	rejected(1, "1", "reject single-slot automatic minimum");
	rejected(1, "3", "reject non-power-of-two minimum");
	rejected(1, "512", "reject minimum above maximum");
	rejected(2, "0", "reject zero maximum");
	rejected(2, "1", "reject maximum below minimum");
	rejected(2, "255", "reject non-power-of-two maximum");
	rejected(2, "2147483648", "reject excessive slot count");
	rejected(2, "4294967296", "reject integer overflow");
	rejected(2, "invalid", "reject malformed integer");
	check(write_number(1, 256) == 0 && read_control(1) == 256,
	      "allow equal minimum and maximum");
	check(write_number(1, 2) == 0, "restore test minimum");
}

static void test_user_state(void)
{
	int p[2], fd, size, status = -1;
	pid_t child;
	long page = sysconf(_SC_PAGESIZE);
	char *data;

	if (!new_pipe(p))
		return;
	check(state_is(p[0], ALLOWED), "new pipe is eligible when enabled");
	size = fcntl(p[0], F_GETPIPE_SZ);
	check(size > 0 && state_is(p[0], ALLOWED),
	      "F_GETPIPE_SZ does not opt out");
	check(write_number(0, 0) == 0 && state_is(p[0], 0),
	      "off disables eligibility without setting user flag");
	check(write_number(0, 1) == 0 && state_is(p[0], ALLOWED),
	      "on restores eligibility of an unmodified pipe");
	check(fcntl(p[1], F_SETPIPE_SZ, size) == size &&
	      state_is(p[0], USER_SET),
	      "successful same-size F_SETPIPE_SZ opts out");
	check(write_number(0, 0) == 0 && write_number(0, 1) == 0 &&
	      state_is(p[0], USER_SET), "off/on preserves user opt-out");
	close(p[0]);
	close(p[1]);

	if (!new_pipe(p))
		return;
	size = fcntl(p[0], F_GETPIPE_SZ);
	check(fcntl(p[1], F_SETPIPE_SZ, 2 * size) == 2 * size &&
	      state_is(p[0], USER_SET), "successful manual grow opts out");
	close(p[0]);
	close(p[1]);

	if (!new_pipe(p))
		return;
	size = fcntl(p[0], F_GETPIPE_SZ);
	check(write_number(0, 0) == 0 &&
	      fcntl(p[1], F_SETPIPE_SZ, size) == size &&
	      state_is(p[0], USER_SET),
	      "manual setting opts out while disabled");
	check(write_number(0, 1) == 0 && state_is(p[0], USER_SET),
	      "enabling preserves setting made while disabled");
	close(p[0]);
	close(p[1]);

	if (!new_pipe(p))
		return;
	fd = dup(p[1]);
	check(fd >= 0 && fcntl(fd, F_SETPIPE_SZ, 2 * page) == 2 * page &&
	      state_is(p[0], USER_SET), "dup shares successful shrink opt-out");
	if (fd >= 0)
		close(fd);
	close(p[0]);
	close(p[1]);

	if (!new_pipe(p))
		return;
	size = fcntl(p[0], F_GETPIPE_SZ);
	child = fork();
	if (!child)
		_exit(fcntl(p[1], F_SETPIPE_SZ, size) == size ? 0 : 1);
	if (child > 0)
		waitpid(child, &status, 0);
	check(child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
	      state_is(p[0], USER_SET), "fork shares user opt-out with parent");
	close(p[0]);
	close(p[1]);

	if (!new_pipe(p))
		return;
	errno = 0;
	check(fcntl(p[1], F_SETPIPE_SZ, 0x80000001UL) == -1 &&
	      errno == EINVAL && state_is(p[0], ALLOWED),
	      "failed invalid request leaves new pipe eligible");
	data = calloc(2, page);
	if (data && write(p[1], data, 2 * page) == 2 * page) {
		errno = 0;
		check(fcntl(p[1], F_SETPIPE_SZ, page) == -1 &&
		      errno == EBUSY && state_is(p[0], ALLOWED),
		      "failed occupied shrink leaves new pipe eligible");
	} else {
		check(0, "prepare occupied shrink");
	}
	free(data);
	check(fcntl(p[1], F_SETPIPE_SZ, fcntl(p[0], F_GETPIPE_SZ)) > 0,
	      "mark pipe after failed requests");
	check(fcntl(p[1], F_SETPIPE_SZ, 0x80000001UL) == -1 &&
	      state_is(p[0], USER_SET),
	      "failed request preserves existing opt-out");
	close(p[0]);
	close(p[1]);
}

static void test_permissions(void)
{
	pid_t child = fork();
	int status = -1;

	if (!child) {
		int p[2], size;

		if (setgid(23001) || setuid(23001))
			_exit(1);
		if (write_number(0, 0) != -1 || pipe(p))
			_exit(2);
		size = fcntl(p[0], F_GETPIPE_SZ);
		errno = 0;
		if (fcntl(p[1], F_SETPIPE_SZ, 0x80000000UL) != -1 ||
		    errno != EPERM || (observe && !state_is(p[0], ALLOWED)))
			_exit(3);
		if (fcntl(p[1], F_SETPIPE_SZ, size) != size ||
		    (observe && !state_is(p[0], USER_SET)))
			_exit(4);
		_exit(0);
	}
	if (child > 0)
		waitpid(child, &status, 0);
	check(child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
	      "unprivileged: controls protected, EPERM preserves eligibility");
}

static void restore_controls(void)
{
	if (write_number(0, 0) || write_number(1, 2) ||
	    write_number(2, saved[2]) || write_number(1, saved[1]) ||
	    write_number(0, saved[0]))
		check(0, "restore original controls");
}

int main(int argc, char **argv)
{
	int init = getpid() == 1, p[2], i;
	int production = argc > 1 && !strcmp(argv[1], "--expect-no-selftest");
	uint32_t state;

	if (init) {
		int console;

		mkdir("/dev", 0755);
		mkdir("/proc", 0755);
		mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
		mount("proc", "/proc", "proc", 0, NULL);
		console = open("/dev/console", O_RDWR);
		if (console >= 0) {
			dup2(console, STDIN_FILENO);
			dup2(console, STDOUT_FILENO);
			dup2(console, STDERR_FILENO);
			if (console > STDERR_FILENO)
				close(console);
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("# constraint day-one tests\n");
	for (i = 0; i < 3; i++)
		saved[i] = read_control(i);
	if (saved[0] < 0 || saved[1] < 0 || saved[2] < 0) {
		check(0, "all adaptive sysctls exist");
		goto done;
	}
	if (init)
		check(saved[0] == 0 && saved[1] == 2 &&
		      saved[2] == (1 << 20) / sysconf(_SC_PAGESIZE),
		      "boot defaults: off, two slots, one MiB maximum");
	test_controls();
	observe = !production;
	if (new_pipe(p)) {
		errno = 0;
		if (production)
			check(ioctl(p[0], STATE_IOCTL, &state) == -1 &&
			      errno == ENOTTY,
			      "normal kernel exposes no test ioctl");
		else
			check(state_is(p[0], ALLOWED),
			      "test observation ioctl available");
		close(p[0]);
		close(p[1]);
	}
	if (observe)
		test_user_state();
	test_permissions();
	restore_controls();
done:
	printf("# %d tests, %d failed\n", count, failures);
	printf("CONSTRAINT_TEST_RESULT: %s\n", failures ? "FAIL" : "PASS");
	if (init) {
		sync();
		reboot(RB_AUTOBOOT);
		for (;;)
			pause();
	}
	return failures ? 1 : 0;
}
