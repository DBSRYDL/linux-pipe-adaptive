// SPDX-License-Identifier: GPL-2.0
/*
 * init for the QEMU test initramfs (tools/adapt/run_qemu_test.sh).
 *
 * Mounts /dev, /proc and /sys, runs the pipe tests, prints one verdict line
 * and resets the machine (QEMU runs with -no-reboot, so that ends the VM).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define ADAPT_SYSCTL "/proc/sys/fs/pipe-adaptive"	/* on/off switch, once it exists */

static int run(char *const argv[])
{
	int st = -1;
	pid_t pid = fork();

	if (pid == 0) {
		execv(argv[0], argv);
		_exit(127);
	}
	waitpid(pid, &st, 0);
	printf("# %s exited with %d\n", argv[0], WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	fflush(stdout);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static int set_adaptive(const char *val)
{
	int fd = open(ADAPT_SYSCTL, O_WRONLY), ok;

	if (fd < 0)
		return -1;
	ok = write(fd, val, 1) == 1;
	close(fd);
	return ok ? 0 : -1;
}

int main(void)
{
	char *smoke[] = { "/bin/pipe_smoke", NULL, NULL };
	char *bench_fixed[] = { "/bin/pipebench", "-H", "-s", "65536", "-m", "4", "-w", "100",
				"-r", "30", "-p", "15", NULL };
	char *bench_auto[] = { "/bin/pipebench", "-s", "0", "-m", "4", "-w", "100",
			       "-r", "30", "-p", "15", NULL };
	int fd, fail = 0;

	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);

	fd = open("/dev/console", O_RDWR);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("\n# adapt test init started\n");

	/* adapt.require_selftest=1 on the kernel command line: the test ioctl must exist */
	fd = open("/proc/cmdline", O_RDONLY);
	if (fd >= 0) {
		char cmdline[1024] = "";

		if (read(fd, cmdline, sizeof(cmdline) - 1) > 0 &&
		    strstr(cmdline, "adapt.require_selftest=1"))
			smoke[1] = "--require-selftest";
		close(fd);
	}

	if (access(ADAPT_SYSCTL, F_OK) == 0) {
		printf("# --- adaptive sizing OFF\n");
		set_adaptive("0");
		fail |= run(smoke);
		printf("# --- adaptive sizing ON\n");
		set_adaptive("1");
		fail |= run(smoke);
		fail |= run(bench_auto);
		set_adaptive("0");
	} else {
		printf("# %s not present: testing the default behaviour only\n", ADAPT_SYSCTL);
		fail |= run(smoke);
	}
	fail |= run(bench_fixed);
	fail |= run(bench_auto);

	printf("ADAPT_TEST_RESULT: %s\n", fail ? "FAIL" : "PASS");
	fflush(stdout);
	sync();
	reboot(RB_AUTOBOOT);
	for (;;)
		pause();
}
