// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static const char *mode;

static void verdict(int ok, const char *name)
{
	printf("ADAPT_TEST %s %s/%s\n", ok ? "PASS" : "FAIL", mode, name);
	if (!ok)
		failures++;
}

static int child_ok(pid_t child)
{
	int status;

	return child > 0 && waitpid(child, &status, 0) == child &&
		WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int transfer_256m(void)
{
	static unsigned char output[65536], input[65536];
	const size_t total = 256UL << 20;
	size_t sent, got, have, i;
	ssize_t count;
	unsigned char value;
	uint64_t checksum = 0, expected = 0;
	int p[2], ok = 1;
	pid_t child;

	for (i = 0; i < sizeof(output); i++)
		output[i] = (i * 31 + (i >> 8) * 17 + 5) & 255;
	if (pipe(p))
		return 0;
	child = fork();
	if (!child) {
		close(p[0]);
		for (sent = 0; sent < total; sent += sizeof(output)) {
			have = 0;
			while (have < sizeof(output)) {
				count = write(p[1], output + have,
					      sizeof(output) - have);
				if (count <= 0)
					_exit(1);
				have += count;
			}
		}
		_exit(0);
	}
	close(p[1]);
	got = 0;
	while ((count = read(p[0], input, sizeof(input))) > 0) {
		for (i = 0; i < (size_t)count; i++) {
			value = output[(got + i) % sizeof(output)];
			ok &= input[i] == value;
			checksum += input[i];
			expected += value;
		}
		got += count;
	}
	close(p[0]);
	return child_ok(child) && count == 0 && got == total && ok &&
		checksum == expected;
}

static int fcntl_sizes(void)
{
	int p[2], ok;
	long page = sysconf(_SC_PAGESIZE);

	if (pipe(p))
		return 0;
	ok = fcntl(p[1], F_SETPIPE_SZ, 131072) == 131072 &&
		fcntl(p[0], F_GETPIPE_SZ) == 131072 &&
		fcntl(p[1], F_SETPIPE_SZ, 5000) == 2 * page &&
		fcntl(p[0], F_GETPIPE_SZ) == 2 * page;
	close(p[0]);
	close(p[1]);
	return ok;
}

static int unprivileged_cap(void)
{
	pid_t child = fork();
	int p[2];

	if (!child) {
		if (setgid(26001) || setuid(26001) || pipe(p))
			_exit(1);
		errno = 0;
		_exit(fcntl(p[1], F_SETPIPE_SZ, 2 << 20) == -1 &&
		      errno == EPERM ? 0 : 2);
	}
	return child_ok(child);
}

static int nonblocking_full(void)
{
	int p[2], cap, wrote = 0, ok;
	long page = sysconf(_SC_PAGESIZE);
	char *data = calloc(1, page);
	ssize_t count;

	if (!data || pipe(p))
		return 0;
	fcntl(p[1], F_SETFL, O_NONBLOCK);
	cap = fcntl(p[0], F_GETPIPE_SZ);
	while ((count = write(p[1], data, page)) > 0)
		wrote += count;
	ok = count == -1 && errno == EAGAIN && wrote == cap;
	close(p[0]);
	close(p[1]);
	free(data);
	return ok;
}

#define WORKERS 4
#define RECORDS 4000
struct record {
	uint32_t magic, writer, seq, check;
	unsigned char data[48];
};

struct seen_records {
	unsigned int count[WORKERS][RECORDS];
};

static int read_record_ok(const struct record *record)
{
	int byte;

	if (record->magic != 0x50495045 || record->writer >= WORKERS ||
	    record->seq >= RECORDS ||
	    record->check != (record->magic ^ record->writer ^ record->seq))
		return 0;
	for (byte = 0; byte < 48; byte++)
		if (record->data[byte] != (unsigned char)
		    (record->writer * 17 + record->seq * 31 + byte))
			return 0;
	return 1;
}

static int four_by_four(void)
{
	struct seen_records *seen = mmap(NULL, sizeof(*seen),
		PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pid_t writers[WORKERS], readers[WORKERS];
	int p[2], i, j, k, ok = 1;

	if (seen == MAP_FAILED || pipe(p))
		return 0;
	for (i = 0; i < WORKERS; i++) {
		writers[i] = fork();
		if (!writers[i]) {
			struct record record = { .magic = 0x50495045,
				.writer = i };

			close(p[0]);
			for (j = 0; j < RECORDS; j++) {
				record.seq = j;
				record.check = record.magic ^ i ^ j;
				for (k = 0; k < 48; k++)
					record.data[k] = i * 17 + j * 31 + k;
				if (write(p[1], &record, sizeof(record)) !=
				    sizeof(record))
					_exit(1);
			}
			_exit(0);
		}
	}
	for (i = 0; i < WORKERS; i++) {
		readers[i] = fork();
		if (!readers[i]) {
			struct record record;
			unsigned int *entry;
			ssize_t count;

			close(p[1]);
			for (;;) {
				count = read(p[0], &record, sizeof(record));
				if (count <= 0)
					break;
				if (count != sizeof(record) ||
				    !read_record_ok(&record))
					_exit(2);
				entry = &seen->count[record.writer][record.seq];
				if (__atomic_fetch_add(entry, 1,
						       __ATOMIC_RELAXED))
					_exit(4);
			}
			_exit(count < 0 ? 5 : 0);
		}
	}
	close(p[0]);
	close(p[1]);
	for (i = 0; i < WORKERS; i++) {
		ok &= child_ok(writers[i]);
		ok &= child_ok(readers[i]);
	}
	for (i = 0; i < WORKERS; i++)
		for (j = 0; j < RECORDS; j++)
			ok &= seen->count[i][j] == 1;
	munmap(seen, sizeof(*seen));
	return ok;
}

int main(int argc, char **argv)
{
	mode = argc > 1 ? argv[1] : "unknown";
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	alarm(180);
	verdict(transfer_256m(), "pipeline-256m");
	verdict(fcntl_sizes(), "fcntl-sizes");
	verdict(unprivileged_cap(), "unprivileged-cap");
	verdict(nonblocking_full(), "nonblock-full");
	verdict(four_by_four(), "four-writers-four-readers");
	return failures ? 1 : 0;
}
