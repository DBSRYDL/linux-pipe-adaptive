/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PIPE_CONSTRAINT_INTERFACE_H
#define PIPE_CONSTRAINT_INTERFACE_H

#define ALLOWED_IOCTL _IO('P', 0x88)
#define GROW_CONTROL "/proc/sys/fs/pipe-adaptive-grow"
#define SHRINK_CONTROL "/proc/sys/fs/pipe-adaptive-shrink"
#define WINDOW_CONTROL "/proc/sys/fs/pipe-adaptive-window-ms"

static int counter(const char *name)
{
	char path[128];

	snprintf(path, sizeof(path), "/sys/kernel/debug/pipe_adapt/%s", name);
	return read_path(path);
}

static void test_shared_interface(void)
{
	const char *hard = "/proc/sys/fs/pipe-user-pages-hard";
	int p[2], size, old_hard = read_path(hard), denied, ok;
	uint64_t pages;

	check(read_path("/proc/sys/fs/pipe-adaptive-min-pages") == -1 &&
	      read_path("/proc/sys/fs/pipe-adaptive-max-pages") == -1,
	      "only team slots names are registered, with no legacy aliases");
	check(read_path(WINDOW_CONTROL) == 100 &&
	      read_path(GROW_CONTROL) == 0 && read_path(SHRINK_CONTROL) == 0,
	      "shared window and candidate controls have stub defaults");
	rejected(2, "512", "reject maximum above current pipe-max-size");
	check(write_path_number(WINDOW_CONTROL, 0) == -1 &&
	      read_path(WINDOW_CONTROL) == 100 &&
	      write_path_number(WINDOW_CONTROL, 60001) == -1,
	      "window bounds reject invalid values without changing state");
	if (!observe) {
		if (new_pipe(p)) {
			check(ioctl(p[0], ALLOWED_IOCTL, 32) == -1 &&
			      errno == ENOTTY,
			      "normal kernel exposes no advisory check ioctl");
			close(p[0]);
			close(p[1]);
		}
		check(write_path_number(GROW_CONTROL, 99) == -1 &&
		      write_path_number(SHRINK_CONTROL, 99) == -1,
		      "production kernel rejects the test oscillator index");
		return;
	}
	if (!new_pipe(p))
		return;
	check(write_number(0, 1) == 0 && write_number(1, 2) == 0 &&
	      write_number(2, 32) == 0, "prepare advisory clamp test");
	size = capacity(p[0]);
	pages = owner_pages(p[0]);
	check(ioctl(p[0], ALLOWED_IOCTL, 64) == 1 &&
	      capacity(p[0]) == size && owner_pages(p[0]) == pages,
	      "allowed previews the clamped target without charging or resizing");
	denied = counter("denied_budget");
	check(denied >= 0 && write_path_number(hard, pages) == 0 &&
	      resize_request(p[0], APPLY_IOCTL, 64) == -EPERM &&
	      capacity(p[0]) == size && owner_pages(p[0]) == pages &&
	      counter("denied_budget") == denied + 1,
	      "resize rechecks budget after an advisory success");
	denied = counter("denied_budget");
	check(ioctl(p[0], ALLOWED_IOCTL, 64) == 0 &&
	      counter("denied_budget") == denied + 1 &&
	      owner_pages(p[0]) == pages,
	      "advisory budget denial counts once without changing accounting");
	check(write_path_number(hard, old_hard) == 0 &&
	      resize_request(p[0], APPLY_IOCTL, 64) == 0 &&
	      capacity(p[0]) == 32,
	      "execution applies the same clamp as the advisory function");
	denied = counter("denied_range");
	check(ioctl(p[0], ALLOWED_IOCTL, 3) == 0 && denied >= 0 &&
	      counter("denied_range") == denied + 1,
	      "range rejection is observable through shared debugfs");
	ok = write_number(2, 256) == 0;
	check(ok, "restore shared maximum after advisory checks");
	close(p[0]);
	close(p[1]);
}

static void test_tick_integration(void)
{
	int p[2], i, ok, grew = 0, shrank = 0, old;
	int grows = counter("grow_count"), shrinks = counter("shrink_count");
	uint64_t written = 0, consumed = 0;

	if (!observe)
		return;
	check(write_number(1, 4) == 0 && write_number(2, 32) == 0 &&
	      write_path_number(WINDOW_CONTROL, 1) == 0 &&
	      write_path_number(GROW_CONTROL, 99) == 0 &&
	      write_path_number(SHRINK_CONTROL, 99) == 0,
	      "enable selftest oscillator through the shared sysctl table");
	if (!new_pipe(p))
		return;
	ok = 1;
	for (i = 0; i < 8; i++) {
		old = capacity(p[0]);
		usleep(20000);
		ok &= patterned_pages(p[1], 1, &written, 1);
		grew |= capacity(p[0]) > old;
		shrank |= capacity(p[0]) < old;
		usleep(20000);
		old = capacity(p[0]);
		ok &= patterned_pages(p[0], 1, &consumed, 0);
		grew |= capacity(p[0]) > old;
		shrank |= capacity(p[0]) < old;
		ok &= capacity(p[0]) >= 4 && capacity(p[0]) <= 32;
	}
	check(ok && grew && shrank && written == consumed &&
	      counter("grow_count") > grows &&
	      counter("shrink_count") > shrinks && counter("decide_count") > 0,
	      "real read/write ticks execute allowed then checked grow/shrink");
	old = capacity(p[0]);
	ok = write_number(0, 0) == 0;
	usleep(20000);
	ok &= patterned_pages(p[1], 1, &written, 1) &&
		patterned_pages(p[0], 1, &consumed, 0);
	check(ok && capacity(p[0]) == old,
	      "same global off switch disables the I/O tick execution");
	ok = manual_request(p[0], 8) == 0 && write_number(0, 1) == 0;
	usleep(20000);
	ok &= patterned_pages(p[1], 1, &written, 1) &&
		patterned_pages(p[0], 1, &consumed, 0);
	check(ok && capacity(p[0]) == 8 && state_is(p[0], USER_SET),
	      "I/O tick preserves a user-selected pipe under the oscillator");
	check(write_path_number(GROW_CONTROL, 0) == 0 &&
	      write_path_number(SHRINK_CONTROL, 0) == 0 &&
	      write_path_number(WINDOW_CONTROL, 100) == 0 &&
	      write_number(1, 2) == 0 && write_number(2, 256) == 0,
	      "restore shared policy controls after I/O hook verification");
	close(p[0]);
	close(p[1]);
}

#endif /* PIPE_CONSTRAINT_INTERFACE_H */
