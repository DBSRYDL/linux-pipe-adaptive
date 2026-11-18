/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PIPE_CONSTRAINT_RELIABILITY_H
#define PIPE_CONSTRAINT_RELIABILITY_H

#include <linux/futex.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>

#define FAULT_ARM _IO('P', 0x84)
#define FAULT_RELEASE _IO('P', 0x85)
#define FAULT_STATUS _IOR('P', 0x86, uint32_t)
#define WAITING_WRITERS _IOR('P', 0x87, uint32_t)
#define FAULT_FAIL 1U
#define FAULT_PAUSE 2U
#define FAULT_ENTERED 4U

static long long monotonic_ms(void)
{
	struct timespec time;

	clock_gettime(CLOCK_MONOTONIC, &time);
	return time.tv_sec * 1000LL + time.tv_nsec / 1000000;
}

static int wait_child(pid_t child, int timeout_ms)
{
	long long deadline = monotonic_ms() + timeout_ms;
	int status;

	if (child <= 0)
		return -1;
	while (monotonic_ms() < deadline) {
		if (waitpid(child, &status, WNOHANG) == child)
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		usleep(1000);
	}
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	return -1;
}

static uint32_t allocation_flags(int fd)
{
	uint32_t flags;

	return ioctl(fd, FAULT_STATUS, &flags) == 0 ? flags : UINT32_MAX;
}

static int wait_allocator(int fd)
{
	long long deadline = monotonic_ms() + 5000;
	uint32_t flags;

	do {
		flags = allocation_flags(fd);
		if (flags != UINT32_MAX && (flags & FAULT_ENTERED))
			return 1;
		usleep(1000);
	} while (monotonic_ms() < deadline);
	return 0;
}

struct start_gate {
	atomic_int ready, go;
	atomic_int result[2];
};

static struct start_gate *new_gate(void)
{
	struct start_gate *gate = mmap(NULL, sizeof(*gate),
		PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	if (gate == MAP_FAILED)
		return NULL;
	atomic_init(&gate->ready, 0);
	atomic_init(&gate->go, 0);
	atomic_init(&gate->result[0], -999);
	atomic_init(&gate->result[1], -999);
	return gate;
}

static void enter_gate(struct start_gate *gate)
{
	atomic_fetch_add(&gate->ready, 1);
	while (!atomic_load(&gate->go))
		syscall(SYS_futex, &gate->go, FUTEX_WAIT, 0, NULL, NULL, 0);
}

static int release_gate(struct start_gate *gate, int workers)
{
	long long deadline = monotonic_ms() + 5000;
	int ready;

	while (atomic_load(&gate->ready) != workers &&
	       monotonic_ms() < deadline)
		usleep(1000);
	ready = atomic_load(&gate->ready) == workers;
	atomic_store(&gate->go, 1);
	syscall(SYS_futex, &gate->go, FUTEX_WAKE, workers, NULL, NULL, 0);
	return ready;
}

static void test_allocation_failures(void)
{
	int p[2], ok;
	uint64_t written = 0, consumed = 0, before;
	long page = sysconf(_SC_PAGESIZE);

	if (!new_pipe(p))
		return;
	before = owner_pages(p[0]);
	ok = patterned_pages(p[1], 6, &written, 1) &&
		patterned_pages(p[0], 2, &consumed, 0);
	ok &= resize_request(p[0], FAULT_ARM, FAULT_FAIL) == 0 &&
		resize_request(p[0], APPLY_IOCTL, 32) == -ENOMEM;
	ok &= capacity(p[0]) == 16 && owner_pages(p[0]) == before &&
		allocation_flags(p[0]) == 0;
	ok &= patterned_pages(p[0], 4, &consumed, 0);
	check(ok, "injected grow ENOMEM preserves data, capacity and budget");
	check(resize_request(p[0], APPLY_IOCTL, 32) == 0 &&
	      capacity(p[0]) == 32 && owner_pages(p[0]) == before + 16,
	      "allocation fault is consumed once and retry can grow");
	ok = patterned_pages(p[1], 4, &written, 1);
	ok &= resize_request(p[0], FAULT_ARM, FAULT_FAIL) == 0 &&
		resize_request(p[0], APPLY_IOCTL, 8) == -ENOMEM;
	ok &= capacity(p[0]) == 32 && owner_pages(p[0]) == before + 16 &&
		allocation_flags(p[0]) == 0;
	ok &= patterned_pages(p[0], 4, &consumed, 0) && written == consumed;
	check(ok, "injected shrink ENOMEM preserves live data and budget");
	check(resize_request(p[0], APPLY_IOCTL, 8) == 0 &&
	      owner_pages(p[0]) == before - 8,
	      "successful shrink releases credits after an allocation failure");
	close(p[0]);
	close(p[1]);
	if (!new_pipe(p))
		return;
	before = owner_pages(p[0]);
	ok = resize_request(p[0], FAULT_ARM, FAULT_FAIL) == 0;
	errno = 0;
	ok &= fcntl(p[0], F_SETPIPE_SZ, 32 * page) == -1 && errno == ENOMEM;
	ok &= capacity(p[0]) == 16 && owner_pages(p[0]) == before &&
		state_is(p[0], ALLOWED) && allocation_flags(p[0]) == 0;
	check(ok, "manual allocation failure rolls back without opting out");
	check(resize_request(p[0], FAULT_ARM, FAULT_FAIL) == 0 &&
	      resize_request(p[0], RAW_IOCTL, 2) == -ENOMEM &&
	      capacity(p[0]) == 16 && owner_pages(p[0]) == before &&
	      allocation_flags(p[0]) == 0,
	      "raw shrink allocation failure does not release credits");
	check(resize_request(p[0], FAULT_ARM, 16) == -EINVAL,
	      "fault control rejects unsupported bits");
	close(p[0]);
	close(p[1]);
}

static int paused_growth(int fail)
{
	int a[2], b[2], entered, competing, status;
	pid_t child;
	unsigned int flags = FAULT_PAUSE | (fail ? FAULT_FAIL : 0);

	if (pipe(a) || pipe(b) || owner_pages(a[0]) != 32 ||
	    resize_request(a[0], FAULT_ARM, flags))
		return 1;
	child = fork();
	if (!child) {
		int ret = resize_request(a[0], APPLY_IOCTL, 32);

		_exit(ret == (fail ? -ENOMEM : 0) ? 0 : 2);
	}
	entered = wait_allocator(a[0]);
	competing = owner_pages(b[0]) == 48 &&
		resize_request(b[0], APPLY_IOCTL, 32) == -EPERM &&
		owner_pages(b[0]) == 48;
	ioctl(a[0], FAULT_RELEASE);
	status = wait_child(child, 5000);
	if (!entered || !competing || status || allocation_flags(a[0]))
		return 3;
	if (capacity(a[0]) != (fail ? 16 : 32) || capacity(b[0]) != 16 ||
	    owner_pages(b[0]) != (fail ? 32 : 48))
		return 4;
	if (fail && (resize_request(b[0], APPLY_IOCTL, 32) ||
		     owner_pages(b[0]) != 48))
		return 5;
	return 0;
}

static int paused_growth_success(void)
{
	return paused_growth(0);
}

static int paused_growth_failure(void)
{
	return paused_growth(1);
}

static int manual_request(int fd, unsigned int slots)
{
	return fcntl(fd, F_SETPIPE_SZ, slots * sysconf(_SC_PAGESIZE)) < 0 ?
		-errno : 0;
}

static int shrink_operation(int fd, unsigned int command)
{
	if (command == F_SETPIPE_SZ)
		return manual_request(fd, 2);
	return resize_request(fd, command, 2);
}

static int paused_shrink(unsigned int command)
{
	int a[2], b[2], entered, competing, status;
	uint64_t written = 0, consumed = 0;
	pid_t child;

	if (pipe(a) || pipe(b) || owner_pages(a[0]) != 32 ||
	    !patterned_pages(a[1], 2, &written, 1) ||
	    resize_request(a[0], FAULT_ARM, FAULT_FAIL | FAULT_PAUSE))
		return 1;
	child = fork();
	if (!child)
		_exit(shrink_operation(a[0], command) == -ENOMEM ? 0 : 2);
	entered = wait_allocator(a[0]);
	competing = owner_pages(b[0]) == 32;
	competing &= resize_request(b[0], APPLY_IOCTL, 32) == -EPERM;
	competing &= owner_pages(b[0]) == 32;
	ioctl(a[0], FAULT_RELEASE);
	status = wait_child(child, 5000);
	if (!entered || !competing || status || allocation_flags(a[0]) ||
	    capacity(a[0]) != 16 || owner_pages(b[0]) != 32)
		return 3;
	if (!patterned_pages(a[0], 2, &consumed, 0) || written != consumed ||
	    shrink_operation(a[0], command) || owner_pages(b[0]) != 18 ||
	    resize_request(b[0], APPLY_IOCTL, 32) || owner_pages(b[0]) != 34)
		return 4;
	return 0;
}

static int paused_auto_shrink(void)
{
	return paused_shrink(APPLY_IOCTL);
}

static int paused_manual_shrink(void)
{
	return paused_shrink(F_SETPIPE_SZ);
}

static int paused_raw_shrink(void)
{
	return paused_shrink(RAW_IOCTL);
}

static int race_operation(int fd, int mixed, int worker)
{
	if (!worker && mixed)
		return manual_request(fd, mixed == 2 ? 8 : 32);
	return resize_request(fd, APPLY_IOCTL, 32);
}

/* mixed=0: two automatic grows; 1: manual versus auto; 2: same-pipe opt-out. */
static int growth_races(int mixed)
{
	struct start_gate *gate = new_gate();
	int round, a[2], b[2], i, ok, result[2];
	pid_t worker[2];

	if (!gate)
		return 1;
	for (round = 0; round < 24; round++) {
		if (pipe(a) || (mixed != 2 && pipe(b)))
			return 2;
		atomic_store(&gate->ready, 0);
		atomic_store(&gate->go, 0);
		for (i = 0; i < 2; i++) {
			atomic_store(&gate->result[i], -999);
			worker[i] = fork();
			if (!worker[i]) {
				int fd = i && mixed != 2 ? b[0] : a[0];
				int ret;

				enter_gate(gate);
				ret = race_operation(fd, mixed, i);
				atomic_store(&gate->result[i], ret);
				_exit(0);
			}
		}
		ok = release_gate(gate, 2);
		for (i = 0; i < 2; i++) {
			ok &= wait_child(worker[i], 10000) == 0;
			result[i] = atomic_load(&gate->result[i]);
		}
		if (mixed == 2) {
			ok &= result[0] == 0 && result[1] == 0 &&
				capacity(a[0]) == 8 && owner_pages(a[0]) == 8 &&
				state_is(a[0], USER_SET);
		} else {
			ok &= (result[0] == 0 && result[1] == -EPERM) ||
				(result[1] == 0 && result[0] == -EPERM);
			ok &= capacity(a[0]) + capacity(b[0]) == 48 &&
				owner_pages(a[0]) == 48;
			if (mixed)
				ok &= state_is(a[0],
					       result[0] ? ALLOWED : USER_SET);
			close(b[0]);
			close(b[1]);
		}
		close(a[0]);
		close(a[1]);
		if (!ok || pipe(a) || owner_pages(a[0]) != 16)
			return 3;
		close(a[0]);
		close(a[1]);
	}
	munmap(gate, sizeof(*gate));
	return 0;
}

static int automatic_races(void)
{
	return growth_races(0);
}

static int mixed_races(void)
{
	return growth_races(1);
}

static int optout_races(void)
{
	return growth_races(2);
}

static int automatic_wakeup(void)
{
	int p[2], done;
	uint64_t written = 0;
	uint32_t waiting = 0;
	long long deadline;
	char *data = calloc(1, sysconf(_SC_PAGESIZE));
	pid_t child;

	if (!data || pipe(p) || !patterned_pages(p[1], 16, &written, 1))
		return 1;
	child = fork();
	if (!child) {
		close(p[0]);
		_exit(write(p[1], data, sysconf(_SC_PAGESIZE)) ==
		      sysconf(_SC_PAGESIZE) ? 0 : 2);
	}
	/* Confirm the child actually blocked; no process drains this pipe. */
	deadline = monotonic_ms() + 5000;
	do {
		if (ioctl(p[0], WAITING_WRITERS, &waiting))
			break;
		if (waiting)
			break;
		usleep(1000);
	} while (monotonic_ms() < deadline);
	done = waitpid(child, NULL, WNOHANG);
	if (!waiting || done || resize_request(p[0], APPLY_IOCTL, 32)) {
		if (done == 0)
			wait_child(child, 1);
		return 3;
	}
	if (wait_child(child, 5000) || capacity(p[0]) != 32 ||
	    owner_pages(p[0]) != 32)
		return 4;
	free(data);
	return 0;
}

static int lifecycle_stress(void)
{
	int anchor[2], p[2], fd, round;
	uint64_t written, consumed;
	pid_t child;

	if (pipe(anchor) || resize_request(anchor[0], RAW_IOCTL, 2))
		return 1;
	for (round = 0; round < 64; round++) {
		if (pipe(p) || owner_pages(anchor[0]) != 18)
			return 2;
		if (round % 4 == 0 &&
		    (resize_request(p[0], FAULT_ARM, FAULT_FAIL) ||
		     resize_request(p[0], APPLY_IOCTL, 64) != -ENOMEM ||
		     owner_pages(anchor[0]) != 18))
			return 3;
		if (resize_request(p[0], APPLY_IOCTL, 64))
			return 4;
		fd = dup(p[1]);
		if (fd < 0)
			return 5;
		child = fork();
		if (!child)
			_exit(fcntl(fd, F_SETPIPE_SZ,
				    8 * sysconf(_SC_PAGESIZE)) > 0 ? 0 : 6);
		if (wait_child(child, 5000) ||
		    resize_request(p[0], APPLY_IOCTL, 128) ||
		    capacity(p[0]) != 8 || !state_is(p[0], USER_SET))
			return 7;
		written = consumed = 0;
		if (!patterned_pages(p[1], 4, &written, 1) ||
		    !patterned_pages(p[0], 4, &consumed, 0) ||
		    written != consumed)
			return 8;
		close(p[0]);
		close(p[1]);
		if (owner_pages(anchor[0]) != 10)
			return 9;
		close(fd);
		if (owner_pages(anchor[0]) != 2)
			return 10;
	}
	return 0;
}

#define STRESS_WRITERS 3
#define STRESS_READERS 2
#define STRESS_RECORDS 4000

struct stress_record {
	uint32_t magic, writer, sequence, checksum;
	unsigned char padding[48];
};

struct data_stress {
	struct start_gate gate;
	atomic_int stop, changes, attempts;
	atomic_int seen[STRESS_WRITERS][STRESS_RECORDS];
};

static void prepare_record(struct stress_record *record, int writer, int seq)
{
	unsigned int byte;

	record->magic = 0x50495045;
	record->writer = writer;
	record->sequence = seq;
	record->checksum = record->magic ^ (writer * 2654435761U) ^ seq;
	for (byte = 0; byte < sizeof(record->padding); byte++)
		record->padding[byte] = writer * 17 + seq * 31 + byte;
}

static int consume_records(struct data_stress *shared,
			   struct stress_record *records, ssize_t bytes,
			   uint32_t *next)
{
	struct stress_record *record;
	unsigned int byte;
	int i;

	if (bytes % sizeof(*records))
		return 3;
	for (i = 0; i < bytes / (ssize_t)sizeof(*records); i++) {
		record = &records[i];
		if (record->magic != 0x50495045 ||
		    record->writer >= STRESS_WRITERS ||
		    record->sequence >= STRESS_RECORDS ||
		    record->sequence < next[record->writer] ||
		    record->checksum != (record->magic ^
		    (record->writer * 2654435761U) ^ record->sequence))
			return 4;
		for (byte = 0; byte < sizeof(record->padding); byte++)
			if (record->padding[byte] != (unsigned char)
			    (record->writer * 17 +
			     record->sequence * 31 + byte))
				return 5;
		next[record->writer] = record->sequence + 1;
		if (atomic_fetch_add(&shared->seen
		    [record->writer][record->sequence], 1))
			return 6;
	}
	return 0;
}

static int automatic_data_stress(void)
{
	struct data_stress *shared = mmap(NULL, sizeof(*shared),
		PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	const int sizes[] = { 2, 4, 8, 16, 64 };
	pid_t writers[STRESS_WRITERS], readers[STRESS_READERS], resizer;
	int p[2], i, j, ok = 1;

	if (shared == MAP_FAILED || pipe(p))
		return 1;
	atomic_init(&shared->gate.ready, 0);
	atomic_init(&shared->gate.go, 0);
	atomic_init(&shared->stop, 0);
	atomic_init(&shared->changes, 0);
	atomic_init(&shared->attempts, 0);
	for (i = 0; i < STRESS_WRITERS; i++)
		for (j = 0; j < STRESS_RECORDS; j++)
			atomic_init(&shared->seen[i][j], 0);
	for (i = 0; i < STRESS_WRITERS; i++) {
		writers[i] = fork();
		if (!writers[i]) {
			struct stress_record record;

			close(p[0]);
			enter_gate(&shared->gate);
			for (j = 0; j < STRESS_RECORDS; j++) {
				prepare_record(&record, i, j);
				if (write(p[1], &record, sizeof(record)) !=
				    sizeof(record))
					_exit(2);
			}
			_exit(0);
		}
	}
	for (i = 0; i < STRESS_READERS; i++) {
		readers[i] = fork();
		if (!readers[i]) {
			struct stress_record records[32];
			uint32_t next[STRESS_WRITERS] = { 0 };
			ssize_t bytes;
			int error;

			close(p[1]);
			enter_gate(&shared->gate);
			for (;;) {
				bytes = read(p[0], records, sizeof(records));
				if (bytes <= 0)
					break;
				error = consume_records(shared, records, bytes,
							next);
				if (error)
					_exit(error);
			}
			_exit(bytes < 0 ? 6 : 0);
		}
	}
	resizer = fork();
	if (!resizer) {
		int turn = 0, before;

		close(p[1]);
		enter_gate(&shared->gate);
		while (!atomic_load(&shared->stop) || turn < 20) {
			before = capacity(p[0]);
			if (resize_request(p[0], APPLY_IOCTL, sizes[turn % 5]))
				_exit(7);
			atomic_fetch_add(&shared->attempts, 1);
			if (capacity(p[0]) != before)
				atomic_fetch_add(&shared->changes, 1);
			turn++;
			usleep(200);
		}
		_exit(0);
	}
	close(p[1]);
	ok &= release_gate(&shared->gate, STRESS_WRITERS + STRESS_READERS + 1);
	for (i = 0; i < STRESS_WRITERS; i++)
		ok &= wait_child(writers[i], 20000) == 0;
	for (i = 0; i < STRESS_READERS; i++)
		ok &= wait_child(readers[i], 10000) == 0;
	atomic_store(&shared->stop, 1);
	ok &= wait_child(resizer, 5000) == 0;
	for (i = 0; i < STRESS_WRITERS; i++)
		for (j = 0; j < STRESS_RECORDS; j++)
			ok &= atomic_load(&shared->seen[i][j]) == 1;
	ok &= atomic_load(&shared->attempts) >= 20 &&
		atomic_load(&shared->changes) > 0 &&
		owner_pages(p[0]) == (uint64_t)capacity(p[0]);
	printf("# automatic stress: %d records, %d attempts, %d changes\n",
	       STRESS_WRITERS * STRESS_RECORDS,
	       atomic_load(&shared->attempts), atomic_load(&shared->changes));
	close(p[0]);
	munmap(shared, sizeof(*shared));
	if (!ok || pipe(p) || owner_pages(p[0]) != 16)
		return 8;
	return 0;
}

static void run_isolated(int (*test)(void), int uid, const char *name)
{
	pid_t child = fork();
	int status;

	if (!child) {
		if (setgid(uid) || setuid(uid))
			_exit(99);
		_exit(test());
	}
	status = wait_child(child, 45000);
	if (status)
		printf("# isolated case uid=%d step=%d\n", uid, status);
	check(status == 0, name);
}

static void test_concurrent_controls(void)
{
	int p[2], i, ok;
	pid_t controller, resizer;

	if (!new_pipe(p))
		return;
	controller = fork();
	if (!controller) {
		for (i = 0; i < 150; i++)
			if (write_number(0, i % 2) ||
			    write_number(1, i % 2 ? 2 : 8) ||
			    write_number(2, i % 2 ? 64 : 256))
				_exit(1);
		_exit(0);
	}
	resizer = fork();
	if (!resizer) {
		uint64_t written = 0, consumed = 0;

		for (i = 0; i < 300; i++)
			if (!patterned_pages(p[1], 1, &written, 1) ||
			    resize_request(p[0], APPLY_IOCTL, i % 2 ? 2 : 64) ||
			    !patterned_pages(p[0], 1, &consumed, 0) ||
			    capacity(p[0]) < 2 || capacity(p[0]) > 256)
				_exit(2);
		_exit(0);
	}
	ok = wait_child(controller, 15000) == 0;
	ok &= wait_child(resizer, 15000) == 0;
	ok &= write_number(0, 1) == 0 && write_number(1, 2) == 0 &&
		write_number(2, 256) == 0 && state_is(p[0], ALLOWED);
	check(ok, "concurrent controls and automatic data path preserve state");
	close(p[0]);
	close(p[1]);
}

static void test_reliability(void)
{
	const char *soft = "/proc/sys/fs/pipe-user-pages-soft";
	const char *hard = "/proc/sys/fs/pipe-user-pages-hard";
	int old_soft = read_path(soft), old_hard = read_path(hard);

	check(write_number(0, 1) == 0 && write_number(1, 2) == 0 &&
	      write_number(2, 256) == 0 && write_path_number(soft, 0) == 0 &&
	      write_path_number(hard, 0) == 0,
	      "prepare reliability test controls");
	test_allocation_failures();
	check(write_path_number(soft, 48) == 0, "set concurrent grow budget");
	run_isolated(paused_growth_success, 25001,
		"paused grow reserves credits before competing allocation");
	run_isolated(paused_growth_failure, 25002,
		"failed paused grow returns credits for a competing retry");
	run_isolated(automatic_races, 25003,
		"24 automatic soft-budget races approve exactly one grow");
	run_isolated(mixed_races, 25004,
		"24 manual/automatic races share one budget transaction");
	check(write_path_number(soft, 0) == 0 &&
	      write_path_number(hard, 48) == 0, "set concurrent hard budget");
	run_isolated(automatic_races, 25005,
		"24 automatic hard-budget races approve exactly one grow");
	check(write_path_number(hard, 0) == 0 &&
	      write_path_number(soft, 40) == 0,
	      "set failed-shrink race budget");
	run_isolated(paused_auto_shrink, 25006,
		"failed automatic shrink never lends speculative credits");
	run_isolated(paused_manual_shrink, 25007,
		"failed manual shrink never lends speculative credits");
	run_isolated(paused_raw_shrink, 25008,
		"failed raw shrink never lends speculative credits");
	check(write_path_number(soft, 0) == 0,
	      "remove caps for lifecycle tests");
	run_isolated(optout_races, 25009,
		"24 same-pipe races preserve the final manual selection");
	run_isolated(automatic_wakeup, 25010,
		"automatic grow wakes a writer on a full undrained pipe");
	run_isolated(lifecycle_stress, 25011,
		"64 fork/dup/fault/close cycles preserve data and accounting");
	run_isolated(automatic_data_stress, 25012,
		"automatic resize preserves every concurrent record exactly once");
	test_concurrent_controls();
	check(write_path_number(soft, old_soft) == 0 &&
	      write_path_number(hard, old_hard) == 0,
	      "restore reliability test budget controls");
}

#endif /* PIPE_CONSTRAINT_RELIABILITY_H */
