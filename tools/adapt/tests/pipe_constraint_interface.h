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

static void test_counter_classification(void)
{
	int p[2], grows, shrinks, denied, busy, ok;
	uint64_t written = 0, consumed = 0;

	if (!observe)
		return;
	check(write_number(0, 1) == 0 && write_number(1, 2) == 0 &&
	      write_number(2, 64) == 0, "prepare counter classification");
	if (!new_pipe(p))
		return;
	grows = counter("grow_count");
	shrinks = counter("shrink_count");
	check(grows >= 0 && shrinks >= 0 &&
	      resize_request(p[0], RAW_IOCTL, 32) == 0 &&
	      resize_request(p[0], RAW_IOCTL, 16) == 0 &&
	      counter("grow_count") == grows &&
	      counter("shrink_count") == shrinks,
	      "raw resize does not count as an automatic resize");
	check(manual_request(p[0], 32) == 0 &&
	      manual_request(p[0], 16) == 0 &&
	      counter("grow_count") == grows &&
	      counter("shrink_count") == shrinks,
	      "manual grow and shrink leave automatic counters unchanged");
	close(p[0]);
	close(p[1]);
	if (!new_pipe(p))
		return;
	check(resize_request(p[0], APPLY_IOCTL, 64) == 0 &&
	      counter("grow_count") == grows + 1,
	      "successful automatic grow is counted exactly once");
	denied = counter("denied_range");
	check(denied >= 0 && resize_request(p[0], APPLY_IOCTL, 128) == 0 &&
	      ioctl(p[0], ALLOWED_IOCTL, 128) == 0 &&
	      capacity(p[0]) == 64 && counter("denied_range") == denied,
	      "already at maximum is keep, not a range denial");
	check(resize_request(p[0], APPLY_IOCTL, 1) == 0 &&
	      capacity(p[0]) == 2 && counter("shrink_count") == shrinks + 1,
	      "successful automatic shrink is counted exactly once");
	check(resize_request(p[0], APPLY_IOCTL, 1) == 0 &&
	      ioctl(p[0], ALLOWED_IOCTL, 1) == 0 &&
	      counter("denied_range") == denied,
	      "already at minimum is keep, not a range denial");
	check(write_number(1, 16) == 0 &&
	      resize_request(p[0], APPLY_IOCTL, 1) == 0 &&
	      capacity(p[0]) == 2 && counter("denied_range") == denied &&
	      write_number(1, 2) == 0,
	      "below-minimum shrink stays put without a range denial");
	busy = counter("ebusy_count");
	ok = resize_request(p[0], RAW_IOCTL, 16) == 0 &&
		patterned_pages(p[1], 9, &written, 1);
	check(ok && busy >= 0 &&
	      resize_request(p[0], APPLY_IOCTL, 4) == 0 &&
	      capacity(p[0]) == 16 && counter("ebusy_count") == busy + 1 &&
	      counter("denied_range") == denied,
	      "occupied shrink defer counts busy instead of range denial");
	check(ioctl(p[0], ALLOWED_IOCTL, 4) == 0 &&
	      counter("ebusy_count") == busy + 2 &&
	      counter("denied_range") == denied,
	      "advisory occupied shrink counts busy once");
	check(resize_request(p[0], RAW_IOCTL, 64) == 0 &&
	      resize_request(p[0], APPLY_IOCTL, 4) == 0 &&
	      capacity(p[0]) == 16 && counter("shrink_count") == shrinks + 2 &&
	      patterned_pages(p[0], 9, &consumed, 0) && written == consumed,
	      "partial shrink counts once and preserves every payload byte");
	check(write_number(2, 256) == 0,
	      "restore maximum after counter classification");
	close(p[0]);
	close(p[1]);
}

static void test_tick_integration(void)
{
	int p[2], i, ok, grew = 0, shrank = 0, old;
	int grows = counter("grow_count"), shrinks = counter("shrink_count");
	uint64_t written = 0, consumed = 0;
	int manual_slots = (128U << 10) / sysconf(_SC_PAGESIZE);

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
	ok = manual_request(p[0], manual_slots) == 0 &&
		write_number(0, 1) == 0;
	/* Sample after the manual resize; subsequent ticks must stay idle. */
	grows = counter("grow_count");
	shrinks = counter("shrink_count");
	for (i = 0; i < 8; i++) {
		usleep(20000);
		ok &= patterned_pages(p[1], 1, &written, 1);
		usleep(20000);
		ok &= patterned_pages(p[0], 1, &consumed, 0);
		ok &= capacity(p[0]) == manual_slots;
	}
	check(ok && state_is(p[0], USER_SET) && written == consumed &&
	      grows >= 0 && shrinks >= 0 &&
	      counter("grow_count") == grows &&
	      counter("shrink_count") == shrinks,
	      "128 KiB user opt-out keeps size and resize counters unchanged");
	check(write_path_number(GROW_CONTROL, 0) == 0 &&
	      write_path_number(SHRINK_CONTROL, 0) == 0 &&
	      write_path_number(WINDOW_CONTROL, 100) == 0 &&
	      write_number(1, 2) == 0 && write_number(2, 256) == 0,
	      "restore shared policy controls after I/O hook verification");
	close(p[0]);
	close(p[1]);
}

/* Fresh unprivileged UID: three pipes start at 48 slots, capped at 64. */
static int tick_budget_child(void)
{
	int pipes[3][2], i, j, round, sum, size;
	uint64_t written[3] = { 0 }, consumed[3] = { 0 };

	for (i = 0; i < 3; i++)
		if (pipe(pipes[i]))
			return 1;
	if (owner_pages(pipes[0][0]) != 48)
		return 2;
	/* Queued pages keep the first grow's budget reserved. */
	for (i = 0; i < 3; i++) {
		usleep(20000);
		if (!patterned_pages(pipes[i][1], 1, &written[i], 1))
			return 3;
	}
	if (capacity(pipes[0][0]) != 32 ||
	    capacity(pipes[1][0]) != 16 || capacity(pipes[2][0]) != 16 ||
	    owner_pages(pipes[0][0]) != 64)
		return 4;
	/* Repeat I/O to exercise shrinking and renewed growth. */
	for (round = 0; round < 8; round++) {
		for (i = 0; i < 3; i++) {
			for (j = 0; j < 2; j++) {
				usleep(20000);
				if (!patterned_pages(pipes[i][j], 1,
					j ? &written[i] : &consumed[i], j))
					return 5;
				sum = capacity(pipes[0][0]) +
					capacity(pipes[1][0]) +
					capacity(pipes[2][0]);
				size = capacity(pipes[i][0]);
				if (size < 4 || size > 32 || sum > 64 ||
				    owner_pages(pipes[0][0]) != (uint64_t)sum)
					return 6;
			}
		}
	}
	for (i = 0; i < 3; i++) {
		if (!patterned_pages(pipes[i][0], 1, &consumed[i], 0) ||
		    written[i] != consumed[i])
			return 7;
		close(pipes[i][0]);
		close(pipes[i][1]);
	}
	return 0;
}

static void run_tick_budget(int uid, const char *name)
{
	/* debugfs is root-only; observe counters from the parent. */
	int denied = counter("denied_budget"), status;
	pid_t child = fork();

	if (!child) {
		if (setgid(uid) || setuid(uid))
			_exit(99);
		_exit(tick_budget_child());
	}
	status = wait_child(child, 45000);
	if (status)
		printf("# oscillator uid=%d step=%d\n", uid, status);
	check(status == 0 && denied >= 0 &&
	      counter("denied_budget") >= denied + 2, name);
}

static void test_tick_budgets(void)
{
	const char *soft = "/proc/sys/fs/pipe-user-pages-soft";
	const char *hard = "/proc/sys/fs/pipe-user-pages-hard";
	int old_soft = read_path(soft), old_hard = read_path(hard);

	if (!observe)
		return;
	check(old_soft >= 0 && old_hard >= 0 &&
	      write_number(0, 0) == 0 && write_number(1, 4) == 0 &&
	      write_number(2, 32) == 0 &&
	      write_path_number(WINDOW_CONTROL, 1) == 0 &&
	      write_path_number(GROW_CONTROL, 99) == 0 &&
	      write_path_number(SHRINK_CONTROL, 99) == 0 &&
	      write_path_number(soft, 64) == 0 &&
	      write_path_number(hard, 0) == 0 && write_number(0, 1) == 0,
	      "prepare multi-pipe oscillator soft-budget scenario");
	run_tick_budget(25001,
		"UID soft cap: oscillator preserves sum, payload and denial count");
	check(write_path_number(soft, 0) == 0 &&
	      write_path_number(hard, 64) == 0,
	      "switch multi-pipe oscillator to hard-budget scenario");
	run_tick_budget(25002,
		"UID hard cap: oscillator preserves sum, payload and denial count");
	check(write_number(0, 0) == 0 &&
	      write_path_number(GROW_CONTROL, 0) == 0 &&
	      write_path_number(SHRINK_CONTROL, 0) == 0 &&
	      write_path_number(WINDOW_CONTROL, 100) == 0 &&
	      write_number(1, 2) == 0 && write_number(2, 256) == 0 &&
	      write_path_number(soft, old_soft) == 0 &&
	      write_path_number(hard, old_hard) == 0 && write_number(0, 1) == 0,
	      "restore controls after multi-pipe oscillator scenarios");
}

#endif /* PIPE_CONSTRAINT_INTERFACE_H */
