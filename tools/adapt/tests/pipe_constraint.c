// SPDX-License-Identifier: GPL-2.0
/* Adaptive constraints and accounting tests; also runs as init in QEMU. */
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
#define RAW_IOCTL _IO('P', 0x80)
#define APPLY_IOCTL _IO('P', 0x82)
#define PAGES_IOCTL _IOR('P', 0x83, uint64_t)
#define USER_SET 1U
#define ALLOWED 2U

static const char *const controls[] = {
	"/proc/sys/fs/pipe-adaptive",
	"/proc/sys/fs/pipe-adaptive-min-slots",
	"/proc/sys/fs/pipe-adaptive-max-slots",
};
static int count, failures, observe, saved[3];

static void check(int ok, const char *name)
{
	printf("%s %d - %s\n", ok ? "ok" : "not ok", ++count, name);
	if (!ok)
		failures++;
}

static int read_path(const char *path)
{
	FILE *file = fopen(path, "r");
	unsigned int value;
	int ok;

	if (!file)
		return -1;
	ok = fscanf(file, "%u", &value) == 1;
	fclose(file);
	return ok ? (int)value : -1;
}

static int read_control(int which)
{
	return read_path(controls[which]);
}

static int write_path(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t done;

	if (fd < 0)
		return -1;
	done = write(fd, value, strlen(value));
	close(fd);
	return done == (ssize_t)strlen(value) ? 0 : -1;
}

static int write_control(int which, const char *value)
{
	return write_path(controls[which], value);
}

static int write_path_number(const char *path, unsigned long long value)
{
	char text[32];

	snprintf(text, sizeof(text), "%llu", value);
	return write_path(path, text);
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
	check(write_number(1, 1) == 0 && read_control(1) == 1 &&
	      write_number(1, 2) == 0,
	      "team interface accepts a one-slot minimum");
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

static int resize_request(int fd, unsigned int command, unsigned long slots)
{
	return ioctl(fd, command, slots) == 0 ? 0 : -errno;
}

static uint64_t owner_pages(int fd)
{
	uint64_t value;

	return ioctl(fd, PAGES_IOCTL, &value) == 0 ? value : UINT64_MAX;
}

static int capacity(int fd)
{
	return fcntl(fd, F_GETPIPE_SZ) / sysconf(_SC_PAGESIZE);
}

static void test_size_constraints(void)
{
	const char *max_path = "/proc/sys/fs/pipe-max-size";
	int p[2], original_max = read_path(max_path);
	uint64_t before;

	if (!new_pipe(p))
		return;
	before = owner_pages(p[0]);
	check(before != UINT64_MAX, "creator accounting can be observed");
	check(write_number(0, 0) == 0 &&
	      resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
	      capacity(p[0]) == 16 && owner_pages(p[0]) == before,
	      "off defers actual resize and preserves accounting");
	check(write_number(0, 1) == 0 && write_number(2, 64) == 0,
	      "enable automatic requests with 64-slot maximum");
	check(resize_request(p[1], APPLY_IOCTL, 0) == -EINVAL &&
	      resize_request(p[1], APPLY_IOCTL, 3) == -EINVAL &&
	      resize_request(p[1], APPLY_IOCTL, 1UL << 31) == -EINVAL &&
	      capacity(p[0]) == 16 && owner_pages(p[0]) == before,
	      "invalid requests preserve capacity and accounting");
	if (sizeof(unsigned long) > 4)
		check(resize_request(p[1], APPLY_IOCTL,
		      (unsigned long)((UINT64_C(1) << 32) + 16)) == -EINVAL,
		      "ioctl argument cannot truncate into a valid request");
	check(resize_request(p[1], APPLY_IOCTL, 128) == 0 &&
	      capacity(p[0]) == 64 && owner_pages(p[0]) == before + 48 &&
	      state_is(p[0], ALLOWED),
	      "automatic grow clamps to maximum and charges once");
	check(resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
	      owner_pages(p[0]) == before + 48,
	      "same-capacity automatic request does not charge twice");
	check(write_number(2, 8) == 0 &&
	      resize_request(p[1], APPLY_IOCTL, 128) == 0 &&
	      capacity(p[0]) == 64,
	      "lowered maximum never turns grow into shrink");
	check(resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
	      capacity(p[0]) == 64,
	      "unchanged policy target does not enforce bounds retroactively");
	check(resize_request(p[1], APPLY_IOCTL, 32) == 0 &&
	      capacity(p[0]) == 8 && owner_pages(p[0]) == before - 8,
	      "shrink can reach a lowered maximum without getting stuck");
	check(resize_request(p[1], APPLY_IOCTL, 1) == 0 &&
	      capacity(p[0]) == 2 && owner_pages(p[0]) == before - 14,
	      "empty shrink clamps to minimum and releases exact budget");
	check(write_number(1, 8) == 0 &&
	      resize_request(p[1], APPLY_IOCTL, 1) == 0 &&
	      capacity(p[0]) == 2,
	      "raised minimum never turns shrink into grow");
	check(resize_request(p[1], APPLY_IOCTL, 4) == 0 &&
	      capacity(p[0]) == 8 && owner_pages(p[0]) == before - 8,
	      "grow can reach a raised minimum without getting stuck");
	check(write_number(1, 2) == 0 && write_number(2, 64) == 0 &&
	      resize_request(p[1], RAW_IOCTL, 2) == 0 &&
	      write_path_number(max_path, 8 * sysconf(_SC_PAGESIZE)) == 0 &&
	      resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
	      capacity(p[0]) == 8,
	      "pipe-max-size constrains automatic root grow");
	check(write_path_number(max_path, original_max) == 0 &&
	      write_number(1, 16) == 0 &&
	      write_path_number(max_path, 8 * sysconf(_SC_PAGESIZE)) == 0 &&
	      resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
	      capacity(p[0]) == 8 &&
	      resize_request(p[1], APPLY_IOCTL, 2) == 0 &&
	      capacity(p[0]) == 8,
	      "infeasible configured interval defers both directions");
	check(original_max > 0 &&
	      write_path_number(max_path, original_max) == 0 &&
	      write_number(1, 2) == 0, "restore system cap and minimum");
	check(fcntl(p[1], F_SETPIPE_SZ, 4 * sysconf(_SC_PAGESIZE)) > 0 &&
	      resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
	      capacity(p[0]) == 4 && state_is(p[0], USER_SET),
	      "actual automatic path preserves manually selected capacity");
	close(p[0]);
	close(p[1]);
}

static int patterned_pages(int fd, int pages, uint64_t *position, int writing)
{
	long page = sysconf(_SC_PAGESIZE);
	unsigned char *data = malloc(page);
	int i, j, ok = data != NULL;

	for (i = 0; ok && i < pages; i++) {
		if (writing) {
			for (j = 0; j < page; j++)
				data[j] = (*position + j) * 31 +
					  ((*position + j) >> 12);
			ok = write(fd, data, page) == page;
		} else {
			ok = read(fd, data, page) == page;
			for (j = 0; ok && j < page; j++)
				ok = data[j] == (unsigned char)
					((*position + j) * 31 +
					 ((*position + j) >> 12));
		}
		if (ok)
			*position += page;
	}
	free(data);
	return ok;
}

static void test_occupied_resize(void)
{
	int p[2], ok;
	uint64_t written = 0, consumed = 0, before;

	if (!new_pipe(p))
		return;
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	fcntl(p[1], F_SETFL, O_NONBLOCK);
	before = owner_pages(p[0]);
	ok = patterned_pages(p[1], 12, &written, 1) &&
		patterned_pages(p[0], 10, &consumed, 0) &&
		patterned_pages(p[1], 10, &written, 1);
	ok &= resize_request(p[1], APPLY_IOCTL, 64) == 0 &&
		capacity(p[0]) == 64 && owner_pages(p[0]) == before + 48;
	ok &= patterned_pages(p[0], 12, &consumed, 0);
	check(ok, "automatic grow preserves wrapped ring data and accounting");
	ok = patterned_pages(p[1], 19, &written, 1);
	ok &= resize_request(p[1], APPLY_IOCTL, 8) == 0 &&
		capacity(p[0]) == 32 && owner_pages(p[0]) == before + 16;
	check(ok, "occupied shrink rounds 19 live slots up to 32");
	check(resize_request(p[1], RAW_IOCTL, 8) == -EBUSY &&
	      capacity(p[0]) == 32 && owner_pages(p[0]) == before + 16,
	      "failed raw shrink neither frees budget nor changes capacity");
	ok = patterned_pages(p[0], 19, &consumed, 0) && written == consumed;
	ok &= resize_request(p[1], APPLY_IOCTL, 1) == 0 &&
		capacity(p[0]) == 2 && owner_pages(p[0]) == before - 14;
	check(ok, "drained automatic shrink preserves all data and accounting");
	close(p[0]);
	close(p[1]);
}

static int budget_child(int uid)
{
	int anchor[2], a[2], b[2], fresh[2];

	if (setgid(uid) || setuid(uid))
		return 1;
	if (pipe(anchor) || resize_request(anchor[1], RAW_IOCTL, 2) ||
	    pipe(a) || pipe(b) || owner_pages(anchor[0]) != 34)
		return 2;
	if (resize_request(a[1], APPLY_IOCTL, 32) ||
	    resize_request(b[1], APPLY_IOCTL, 32) ||
	    owner_pages(anchor[0]) != 66)
		return 3;
	if (resize_request(a[1], APPLY_IOCTL, 64) != -EPERM ||
	    capacity(a[0]) != 32 || owner_pages(anchor[0]) != 66 ||
	    !state_is(a[0], ALLOWED))
		return 4;
	close(b[0]);
	close(b[1]);
	if (owner_pages(anchor[0]) != 34 ||
	    resize_request(a[1], APPLY_IOCTL, 64) ||
	    owner_pages(anchor[0]) != 66)
		return 5;
	if (resize_request(a[1], APPLY_IOCTL, 2) ||
	    owner_pages(anchor[0]) != 4)
		return 6;
	close(a[0]);
	close(a[1]);
	if (owner_pages(anchor[0]) != 2)
		return 7;
	close(anchor[0]);
	close(anchor[1]);
	if (pipe(fresh) || owner_pages(fresh[0]) != 16)
		return 8;
	return 0;
}

static void run_budget_child(int uid, const char *name)
{
	pid_t child = fork();
	int status = -1;

	if (!child)
		_exit(budget_child(uid));
	if (child > 0)
		waitpid(child, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		printf("# budget child step %d\n",
		       WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	check(child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0, name);
}

static void test_budgets(void)
{
	const char *soft = "/proc/sys/fs/pipe-user-pages-soft";
	const char *hard = "/proc/sys/fs/pipe-user-pages-hard";
	int old_soft = read_path(soft), old_hard = read_path(hard), p[2];
	int status = -1;
	uint64_t before;
	pid_t child;

	check(old_soft >= 0 && old_hard >= 0 &&
	      write_path_number(soft, 66) == 0 &&
	      write_path_number(hard, 0) == 0, "prepare soft-only UID budget");
	run_budget_child(24001,
		"soft limit: equality, denial rollback, shrink and final close");
	check(write_path_number(soft, 0) == 0 &&
	      write_path_number(hard, 66) == 0, "prepare hard-only UID budget");
	run_budget_child(24002,
		"hard limit: equality, denial rollback, shrink and final close");
	check(write_path_number(hard, 0) == 0 && write_number(2, 256) == 0,
	      "zero soft and hard limits disable both UID caps");
	if (new_pipe(p)) {
		before = owner_pages(p[0]);
		check(resize_request(p[1], APPLY_IOCTL, 256) == 0 &&
		      capacity(p[0]) == 256 &&
		      owner_pages(p[0]) == before + 240,
		      "automatic grow works with both UID limits disabled");
		close(p[0]);
		close(p[1]);
	}
	if (new_pipe(p)) {
		before = owner_pages(p[0]);
		check(before != UINT64_MAX &&
		      write_path_number(soft, before) == 0 &&
		      resize_request(p[1], APPLY_IOCTL, 32) == -EPERM &&
		      owner_pages(p[0]) == before,
		      "root automatic grow obeys budget and rolls back reservation");
		check(write_path_number(soft, 1) == 0 &&
		      resize_request(p[1], APPLY_IOCTL, 2) == 0 &&
		      capacity(p[0]) == 2 && owner_pages(p[0]) == before - 14,
		      "over-budget root can still shrink automatically");
		check(fcntl(p[1], F_SETPIPE_SZ,
		      4 * sysconf(_SC_PAGESIZE)) > 0 && capacity(p[0]) == 4,
		      "manual root grow retains the existing capability exemption");
		close(p[0]);
		close(p[1]);
	}
	check(write_path_number(soft, 0) == 0,
	      "remove soft limit before creator-identity test");
	if (new_pipe(p)) {
		before = owner_pages(p[0]);
		child = fork();
		if (!child) {
			if (setgid(24003) || setuid(24003))
				_exit(1);
			_exit(resize_request(p[1], APPLY_IOCTL, 32) ? 2 : 0);
		}
		if (child > 0)
			waitpid(child, &status, 0);
		check(child > 0 && WIFEXITED(status) &&
		      WEXITSTATUS(status) == 0 && capacity(p[0]) == 32 &&
		      owner_pages(p[0]) == before + 16,
		      "changed caller UID still charges the original pipe creator");
		close(p[0]);
		close(p[1]);
	}
	check(write_path_number(soft, old_soft) == 0 &&
	      write_path_number(hard, old_hard) == 0,
	      "restore original UID budget controls");
}

#include "pipe_constraint_reliability.h"
#include "pipe_constraint_interface.h"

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
		mkdir("/sys", 0755);
		mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
		mount("proc", "/proc", "proc", 0, NULL);
		mount("sysfs", "/sys", "sysfs", 0, NULL);
		mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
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
	printf("# adaptive constraint tests\n");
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
		if (production) {
			check(ioctl(p[0], STATE_IOCTL, &state) == -1 &&
			      errno == ENOTTY,
			      "normal kernel exposes no test ioctl");
			check(resize_request(p[0], RAW_IOCTL, 16) == -ENOTTY,
			      "normal kernel exposes no raw resize ioctl");
			check(resize_request(p[0], APPLY_IOCTL, 16) == -ENOTTY,
			      "normal kernel exposes no automatic test ioctl");
			check(owner_pages(p[0]) == UINT64_MAX,
			      "normal kernel exposes no accounting test ioctl");
			check(resize_request(p[0], FAULT_ARM,
					     FAULT_FAIL) == -ENOTTY,
			      "normal kernel exposes no allocation fault control");
			check(ioctl(p[0], FAULT_RELEASE) == -1 &&
			      errno == ENOTTY,
			      "normal kernel exposes no allocation pause release");
			errno = 0;
			check(allocation_flags(p[0]) == UINT32_MAX &&
			      errno == ENOTTY,
			      "normal kernel exposes no allocation fault status");
			check(ioctl(p[0], WAITING_WRITERS, &state) == -1 &&
			      errno == ENOTTY,
			      "normal kernel exposes no waiting-writer test query");
		} else {
			check(state_is(p[0], ALLOWED),
			      "test observation ioctl available");
		}
		close(p[0]);
		close(p[1]);
	}
	if (observe) {
		test_user_state();
		test_size_constraints();
		test_occupied_resize();
		test_budgets();
		test_reliability();
	}
	test_shared_interface();
	test_counter_classification();
	test_tick_integration();
	test_tick_budgets();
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
