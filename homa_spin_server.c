// Homa server that spins for a fixed service time per request.
//
// One Homa socket with a -b bpage receive pool. One thread per core in -c,
// pinned; every thread blocks in recvmsg on the socket. For each request
// a thread spins for -t microseconds, then replies with -r bytes.
//
// Usage: homa_spin_server -p 4000 -c 0-19 [-t 20] [-b 96] [-r 100]
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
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

#define MAX_THREADS 256

static int port = 4000, reply_bytes = 100, service_us = 20, bpages = 96;
static int cores[MAX_THREADS], ncores, fd;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void *worker(void *arg)
{
	int core = (int)(long)arg;
	struct homa_recvmsg_args rargs;
	struct homa_sendmsg_args sargs;
	char reply[4096] = { 0 };
	struct sockaddr_in6 peer;	/* big enough for v4 and v6 peers */
	struct iovec iov = { reply, (size_t)reply_bytes };
	struct msghdr rh, sh;
	cpu_set_t set;
	uint64_t end;

	CPU_ZERO(&set);
	CPU_SET(core, &set);
	pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
	memset(&rargs, 0, sizeof(rargs));
	for (;;) {
		memset(&rh, 0, sizeof(rh));
		rh.msg_name = &peer;
		rh.msg_namelen = sizeof(peer);
		rh.msg_control = &rargs;
		rh.msg_controllen = sizeof(rargs);
		rargs.id = 0;	/* bpages of the last request go back here */
		if (recvmsg(fd, &rh, 0) < 0) {
			if (errno != EINTR)
				perror("recvmsg");
			continue;
		}
		end = now_ns() + service_us * 1000ULL;
		while (now_ns() < end)
			__asm__ volatile("pause");

		memset(&sargs, 0, sizeof(sargs));
		sargs.id = rargs.id;
		memset(&sh, 0, sizeof(sh));
		sh.msg_name = &peer;
		sh.msg_namelen = rh.msg_namelen;
		sh.msg_iov = &iov;
		sh.msg_iovlen = 1;
		sh.msg_control = &sargs;
		sh.msg_controllen = sizeof(sargs);
		if (sendmsg(fd, &sh, 0) < 0)
			perror("sendmsg(reply)");
	}
	return NULL;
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
	struct sockaddr_in addr = { .sin_family = AF_INET };
	struct homa_rcvbuf_args rb;
	size_t region_bytes;
	void *region;
	pthread_t tid;
	int opt;

	while ((opt = getopt(argc, argv, "p:c:t:b:r:")) != -1) {
		switch (opt) {
		case 'p': port = atoi(optarg); break;
		case 'c': parse_cores(optarg); break;
		case 't': service_us = atoi(optarg); break;
		case 'b': bpages = atoi(optarg); break;
		case 'r': reply_bytes = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s -p port -c cores -t service_us "
				"[-b bpages] [-r reply_bytes]\n", argv[0]);
			return 1;
		}
	}
	if (ncores == 0 || reply_bytes < 1 || reply_bytes > 4096 ||
	    bpages < 1 || service_us < 0) {
		fprintf(stderr, "need -c, 1 <= -r <= 4096, -b >= 1, -t >= 0\n");
		return 1;
	}
	fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_HOMA);
	addr.sin_port = htons(port);
	region_bytes = (size_t)bpages * HOMA_BPAGE_SIZE;
	region = mmap(NULL, region_bytes, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	rb.start = (uintptr_t)region;
	rb.length = region_bytes;
	if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
	    region == MAP_FAILED ||
	    setsockopt(fd, IPPROTO_HOMA, SO_HOMA_RCVBUF, &rb, sizeof(rb))) {
		perror("server socket setup");
		return 1;
	}
	for (int i = 1; i < ncores; i++)
		pthread_create(&tid, NULL, worker, (void *)(long)cores[i]);
	fprintf(stderr, "homa_spin_server: port %d, %d threads, %d bpages, %d us\n",
		port, ncores, bpages, service_us);
	worker((void *)(long)cores[0]);
	return 0;
}
