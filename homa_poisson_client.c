// Open-loop Poisson Homa client.
//
// Each worker thread owns one Homa socket and is pinned to one core. It
// sends requests of -q bytes at exponential gaps (mean rate -r / threads,
// so -r is the rate of the whole process) and polls recvmsg(MSG_DONTWAIT)
// between sends. A late send goes out at once: there is no in-flight
// window. sendmsg uses MSG_DONTWAIT; if the socket has no wmem it returns
// EAGAIN, and the request is counted as dropped and not retried.
// The send time rides in completion_cookie; RTT = receive time - send time.
// Requests sent in [warmup, warmup + duration) are measured.
//
// Output, one summary line, then the RTT histogram:
//   summary offered=<rps> sent=<n> done=<n> achieved=<rps> p50=<us> p90=<us>
//           p99=<us> p999=<us> max=<us> lost=<n> dropped=<n>
//   hist <bin_0.1us> <count>      (non-zero bins only)
// achieved = done / duration. lost = recvmsg errors (e.g. RPC timeouts).
//
// Usage: homa_poisson_client -s 10.0.1.1 -p 4000 -r 20000 -c 1-6
//                            [-q 1052] [-b 256] [-w 1] [-d 5]
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "homa.h"

#define MAX_THREADS 64
#define NBINS (10 * 1000 * 1000)	/* 0.1 us bins up to 1 s */

static struct sockaddr_in server = { .sin_family = AF_INET };
static double rate = 100000, warmup_s = 1, dur_s = 5;
static int req_bytes = 1052, bpages = 256, cores[MAX_THREADS], ncores;
static uint64_t t0, win_lo, win_hi;

struct wstat {
	uint64_t sent, done, lost, dropped;
	uint32_t *hist;
} st[MAX_THREADS];

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void *worker(void *arg)
{
	int idx = (int)(long)arg, fd;
	struct wstat *w = &st[idx];
	double mean_gap_ns = 1e9 * ncores / rate;
	uint64_t next, stop = win_hi + 200000000ULL; /* 200 ms drain */
	/* Independent streams per thread, process and host. */
	uint64_t seed = now_ns() ^ ((uint64_t)getpid() << 20) ^
			((uint64_t)gethostid() << 32) ^ ((uint64_t)idx << 48);
	unsigned short xs[3] = { (unsigned short)seed,
				 (unsigned short)(seed >> 16),
				 (unsigned short)(seed >> 32 ^ seed >> 48) };
	static char req[1 << 20];
	struct homa_recvmsg_args rargs;
	struct homa_sendmsg_args sargs;
	struct homa_rcvbuf_args rb;
	struct iovec iov = { req, (size_t)req_bytes };
	size_t region_bytes = (size_t)bpages * HOMA_BPAGE_SIZE;
	struct sockaddr_in6 peer;
	struct msghdr h;
	cpu_set_t set;
	void *region;

	CPU_ZERO(&set);
	CPU_SET(cores[idx], &set);
	pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
	fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_HOMA);
	region = mmap(NULL, region_bytes, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	rb.start = (uintptr_t)region;
	rb.length = region_bytes;
	if (fd < 0 || region == MAP_FAILED ||
	    setsockopt(fd, IPPROTO_HOMA, SO_HOMA_RCVBUF, &rb, sizeof(rb))) {
		perror("client socket setup");
		exit(1);
	}
	w->hist = calloc(NBINS, sizeof(uint32_t));
	memset(&rargs, 0, sizeof(rargs));
	next = t0 + (uint64_t)(-log(1.0 - erand48(xs)) * mean_gap_ns);

	for (;;) {
		uint64_t now = now_ns();

		if (now >= next && next < win_hi) {
			memset(&sargs, 0, sizeof(sargs));
			sargs.completion_cookie = now;
			memset(&h, 0, sizeof(h));
			h.msg_name = &server;
			h.msg_namelen = sizeof(server);
			h.msg_iov = &iov;
			h.msg_iovlen = 1;
			h.msg_control = &sargs;
			h.msg_controllen = sizeof(sargs);
			next += (uint64_t)(-log(1.0 - erand48(xs)) *
					   mean_gap_ns);
			/* Never block: a thread blocked in sendmsg cannot
			 * receive the replies that free its wmem.
			 */
			if (sendmsg(fd, &h, MSG_DONTWAIT) < 0) {
				if (errno != EAGAIN) {
					perror("sendmsg");
					exit(1);
				}
				if (now >= win_lo)
					w->dropped++;
			} else if (now >= win_lo) {
				w->sent++;
			}
			continue;
		}
		if (now >= stop)
			break;
		memset(&h, 0, sizeof(h));
		h.msg_name = &peer;
		h.msg_namelen = sizeof(peer);
		h.msg_control = &rargs;
		h.msg_controllen = sizeof(rargs);
		rargs.id = 0;
		if (recvmsg(fd, &h, MSG_DONTWAIT) < 0) {
			if (errno != EAGAIN && errno != EINTR)
				w->lost++;
			continue;
		}
		now = now_ns();
		if (rargs.completion_cookie >= win_lo &&
		    rargs.completion_cookie < win_hi) {
			uint64_t bin = (now - rargs.completion_cookie) / 100;

			w->hist[bin < NBINS ? bin : NBINS - 1]++;
			w->done++;
		}
	}
	return NULL;
}

static double pct(uint64_t *hist, uint64_t total, double p)
{
	uint64_t want = (uint64_t)ceil(p * total), acc = 0;

	for (int i = 0; i < NBINS; i++) {
		acc += hist[i];
		if (acc >= want && acc)
			return i / 10.0;
	}
	return NAN;
}

static void parse_cores(char *s)
{
	for (char *tok = strtok(s, ","); tok; tok = strtok(NULL, ",")) {
		int a, b;

		if (sscanf(tok, "%d-%d", &a, &b) != 2)
			b = a = atoi(tok);
		for (int c = a; c <= b && ncores < MAX_THREADS; c++)
			cores[ncores++] = c;
	}
}

int main(int argc, char **argv)
{
	pthread_t tids[MAX_THREADS];
	uint64_t *hist, sent = 0, done = 0, lost = 0, dropped = 0;
	int opt, maxbin = 0;

	server.sin_port = htons(4000);
	while ((opt = getopt(argc, argv, "s:p:r:c:q:b:w:d:")) != -1) {
		switch (opt) {
		case 's': inet_pton(AF_INET, optarg, &server.sin_addr); break;
		case 'p': server.sin_port = htons(atoi(optarg)); break;
		case 'r': rate = atof(optarg); break;
		case 'c': parse_cores(optarg); break;
		case 'q': req_bytes = atoi(optarg); break;
		case 'b': bpages = atoi(optarg); break;
		case 'w': warmup_s = atof(optarg); break;
		case 'd': dur_s = atof(optarg); break;
		default:
			fprintf(stderr, "usage: %s -s ip [-p port] -r rps -c cores "
				"[-q bytes] [-b bpages] [-w s] [-d s]\n", argv[0]);
			return 1;
		}
	}
	if (!ncores || !server.sin_addr.s_addr || req_bytes < 1 ||
	    req_bytes > (1 << 20) || bpages < 1) {
		fprintf(stderr, "need -s, -c, 1 <= -q <= 1M, -b >= 1\n");
		return 1;
	}
	t0 = now_ns() + 100000000ULL;	/* sockets up before the first send */
	win_lo = t0 + (uint64_t)(warmup_s * 1e9);
	win_hi = win_lo + (uint64_t)(dur_s * 1e9);
	for (int i = 0; i < ncores; i++)
		pthread_create(&tids[i], NULL, worker, (void *)(long)i);
	hist = calloc(NBINS, sizeof(uint64_t));
	for (int i = 0; i < ncores; i++) {
		pthread_join(tids[i], NULL);
		sent += st[i].sent;
		done += st[i].done;
		lost += st[i].lost;
		dropped += st[i].dropped;
		for (int b = 0; b < NBINS; b++)
			hist[b] += st[i].hist[b];
	}
	for (int b = 0; b < NBINS; b++)
		if (hist[b])
			maxbin = b;
	printf("summary offered=%.0f sent=%lu done=%lu achieved=%.0f p50=%.1f "
	       "p90=%.1f p99=%.1f p999=%.1f max=%.1f lost=%lu dropped=%lu\n",
	       rate, sent, done, done / dur_s, pct(hist, done, 0.5),
	       pct(hist, done, 0.9), pct(hist, done, 0.99),
	       pct(hist, done, 0.999), maxbin / 10.0, lost, dropped);
	for (int b = 0; b < NBINS; b++)
		if (hist[b])
			printf("hist %d %lu\n", b, hist[b]);
	return 0;
}
