// SPDX-License-Identifier: GPL-2.0
/*
 * pipebench.c - pipe capacity vs. performance benchmark
 *
 *   producer --(pipe)--> consumer
 *
 * producer : "computes" for -w microseconds per 4 KiB chunk, then writes it.
 *            -m and -w take comma-separated lists to build phases, e.g.
 *            -m 6,192,12 -w 2000,100,2000  =  slow, fast, slow.
 * consumer : reads as fast as it can, but
 *              -r/-p : runs for r ms, then pauses for p ms (bursty consumer)
 *              -c    : "computes" for c microseconds per 4 KiB read (slow consumer)
 * capacity : -s BYTES sets a fixed size with F_SETPIPE_SZ.
 *            -s 0 leaves the pipe alone. Use this to measure adaptive sizing:
 *            a pipe whose size was set by the user is excluded from it.
 *
 * measured : elapsed time, throughput,
 *            writer blocked time / count (time waiting for free space),
 *            pipe-full ratio and average occupancy (FIONREAD, every 0.5 ms),
 *            capacity over time (F_GETPIPE_SZ, every 0.5 ms): average, min,
 *            max and number of observed changes,
 *            context switches of writer and reader (wait4 rusage)
 *
 * Output is one CSV line; -H prints the header line first.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define CHUNK 4096			/* one write = one page = one pipe slot */
#define MAX_PHASES 16

struct report {
	long long t_ns;			/* producer: start time, consumer: end time */
	long long blocked_ns;		/* producer only */
	long long blocks;		/* producer only */
};

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* burn CPU for ns nanoseconds (stands for real computation) */
static void spin_ns(long long ns)
{
	long long end = now_ns() + ns;

	while (now_ns() < end)
		;
}

static int parse_list(const char *s, long *out)
{
	char *copy = strdup(s), *tok, *save;
	int n = 0;

	for (tok = strtok_r(copy, ",", &save); tok && n < MAX_PHASES;
	     tok = strtok_r(NULL, ",", &save))
		out[n++] = atol(tok);
	free(copy);
	return n;
}

static void producer(int wfd, int repfd, int nphase, const long *mib, const long *work_us)
{
	static char buf[CHUNK];
	struct report rep = { 0, 0, 0 };
	struct pollfd pfd = { .fd = wfd, .events = POLLOUT };
	int ph;

	memset(buf, 'x', sizeof(buf));
	fcntl(wfd, F_SETFL, O_NONBLOCK);
	rep.t_ns = now_ns();

	for (ph = 0; ph < nphase; ph++) {
		long long left = (long long)mib[ph] << 20;
		long long work_ns = work_us[ph] * 1000LL;

		for (; left > 0; left -= CHUNK) {
			int off = 0;

			spin_ns(work_ns);			/* produce one chunk */
			while (off < CHUNK) {
				ssize_t n = write(wfd, buf + off, CHUNK - off);

				if (n < 0 && errno == EAGAIN) {	/* full: the writer must wait */
					long long t0 = now_ns();

					poll(&pfd, 1, -1);
					rep.blocked_ns += now_ns() - t0;
					rep.blocks++;
					continue;
				}
				if (n < 0) {
					perror("write");
					_exit(1);
				}
				off += n;
			}
		}
	}
	close(wfd);
	if (write(repfd, &rep, sizeof(rep)) != sizeof(rep))
		_exit(1);
	_exit(0);
}

static void consumer(int rfd, int repfd, long long run_ns, long long pause_ns,
		     long long work_ns)
{
	static char buf[65536];
	struct report rep = { 0, 0, 0 };
	long long cycle = now_ns();

	for (;;) {
		ssize_t n;

		if (run_ns > 0 && now_ns() - cycle >= run_ns) {	/* pause phase */
			struct timespec ts = { pause_ns / 1000000000LL,
					       pause_ns % 1000000000LL };

			nanosleep(&ts, NULL);
			cycle = now_ns();
		}
		n = read(rfd, buf, sizeof(buf));
		if (n <= 0)
			break;
		if (work_ns > 0)
			spin_ns(work_ns * n / CHUNK);		/* consume the data */
	}
	rep.t_ns = now_ns();
	if (write(repfd, &rep, sizeof(rep)) != sizeof(rep))
		_exit(1);
	_exit(0);
}

int main(int argc, char **argv)
{
	long size = 65536, mib[MAX_PHASES] = { 128 }, work_us[MAX_PHASES] = { 100 };
	long run_ms = 0, pause_ms = 0, cwork_us = 0, total_mib = 0;
	int nm = 1, nw = 1, header = 0;
	const char *trace = NULL;
	int opt, p[2], prep[2], crep[2], cap, cap_start, st, i;
	pid_t wp, rp;
	struct rusage wru, rru;
	struct report wrep, rrep;
	long long samples = 0, full = 0, occ_sum = 0, cap_sum = 0, t0;
	int cap_min, cap_max, cap_prev, cap_changes = 0;
	int wdone = 0, rdone = 0;
	FILE *tf = NULL;
	double elapsed_ms;

	while ((opt = getopt(argc, argv, "s:m:w:r:p:c:t:H")) != -1) {
		switch (opt) {
		case 's': size = atol(optarg); break;		/* capacity (bytes), 0 = do not set */
		case 'm': nm = parse_list(optarg, mib); break;	/* data per phase (MiB) */
		case 'w': nw = parse_list(optarg, work_us); break; /* producer work per chunk (us) */
		case 'r': run_ms = atol(optarg); break;		/* consumer run phase (ms) */
		case 'p': pause_ms = atol(optarg); break;	/* consumer pause phase (ms) */
		case 'c': cwork_us = atol(optarg); break;	/* consumer work per chunk (us) */
		case 't': trace = optarg; break;		/* occupancy/capacity trace (csv) */
		case 'H': header = 1; break;
		default:
			fprintf(stderr,
				"usage: %s [-s bytes|0] [-m MiB[,MiB..]] [-w us[,us..]] [-r ms -p ms] [-c us] [-t file] [-H]\n",
				argv[0]);
			return 1;
		}
	}
	if (nm != nw || nm < 1) {
		fprintf(stderr, "-m and -w need the same number of entries\n");
		return 1;
	}
	for (i = 0; i < nm; i++)
		total_mib += mib[i];

	if (pipe(p) || pipe(prep) || pipe(crep)) {
		perror("pipe");
		return 1;
	}
	if (size > 0 && fcntl(p[1], F_SETPIPE_SZ, size) < 0) {
		perror("F_SETPIPE_SZ");
		return 1;
	}
	cap = cap_start = cap_min = cap_max = cap_prev = fcntl(p[1], F_GETPIPE_SZ);

	wp = fork();
	if (wp == 0) {
		close(p[0]);
		producer(p[1], prep[1], nm, mib, work_us);
	}
	rp = fork();
	if (rp == 0) {
		close(p[1]);
		consumer(p[0], crep[1], run_ms * 1000000LL, pause_ms * 1000000LL,
			 cwork_us * 1000LL);
	}
	close(p[1]);			/* the parent keeps only the read end, for sampling */

	if (trace) {
		tf = fopen(trace, "w");
		if (tf)
			fprintf(tf, "t_ms,occupancy_bytes,capacity_bytes\n");
	}

	/* sample occupancy and capacity every 0.5 ms until both children exit */
	t0 = now_ns();
	while (!wdone || !rdone) {
		int occ = 0;

		if (!wdone && wait4(wp, &st, WNOHANG, &wru) == wp)
			wdone = 1;
		if (!rdone && wait4(rp, &st, WNOHANG, &rru) == rp)
			rdone = 1;
		if (!wdone && ioctl(p[0], FIONREAD, &occ) == 0) {
			cap = fcntl(p[0], F_GETPIPE_SZ);
			samples++;
			occ_sum += occ;
			cap_sum += cap;
			if (cap != cap_prev)
				cap_changes++;
			cap_prev = cap;
			if (cap < cap_min)
				cap_min = cap;
			if (cap > cap_max)
				cap_max = cap;
			if (occ >= cap * 9LL / 10)
				full++;
			if (tf)
				fprintf(tf, "%.1f,%d,%d\n", (now_ns() - t0) / 1e6, occ, cap);
		}
		usleep(500);
	}
	if (tf)
		fclose(tf);

	if (read(prep[0], &wrep, sizeof(wrep)) != sizeof(wrep) ||
	    read(crep[0], &rrep, sizeof(rrep)) != sizeof(rrep)) {
		fprintf(stderr, "child report missing\n");
		return 1;
	}

	elapsed_ms = (rrep.t_ns - wrep.t_ns) / 1e6;

	if (header)
		printf("cap_start,elapsed_ms,mibps,blocked_ms,blocked_ratio,blocks,full_ratio,"
		       "avg_occ,avg_cap,cap_min,cap_max,cap_changes,w_vcsw,w_ivcsw,r_vcsw,r_ivcsw\n");
	printf("%d,%.1f,%.2f,%.1f,%.4f,%lld,%.4f,%.0f,%.0f,%d,%d,%d,%ld,%ld,%ld,%ld\n",
	       cap_start, elapsed_ms, total_mib / (elapsed_ms / 1000.0),
	       wrep.blocked_ns / 1e6, wrep.blocked_ns / 1e6 / elapsed_ms, wrep.blocks,
	       samples ? (double)full / samples : 0.0,
	       samples ? (double)occ_sum / samples : 0.0,
	       samples ? (double)cap_sum / samples : (double)cap_start,
	       cap_min, cap_max, cap_changes,
	       wru.ru_nvcsw, wru.ru_nivcsw, rru.ru_nvcsw, rru.ru_nivcsw);
	return 0;
}
