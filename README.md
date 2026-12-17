# Homa soft lockups in the buffer-pool waiting list

Reproduction of soft lockups on a Homa server whose receive buffer pool
is full, for [PlatformLab/HomaModule#163](https://github.com/PlatformLab/HomaModule/pull/163).

When the pool of a server is full, `homa_pool_get_pages` puts each new
RPC on `pool->waiting_for_bufs`. `homa_pool_enqueue` keeps that list
sorted by message length: holding the pool lock, it walks the list from
the head until it finds a longer message (`homa_pool.c:236`). With
equal-length requests, every walk goes to the end of the list, and the
list has no bound. Under overload, softirq handlers on many cores queue
for the pool lock behind these walks, and cores stay in softirq for more
than 20 s.

## Results

One run of the commands in [Reproduce](#reproduce) on three freshly
booted xl170 nodes: `./run.sh main fix main fix main fix main fix`.
All numbers come from `logs/bench.log`; `logs/node0-load<n>-main.dmesg`
is node0's kernel log after each load with soft lockups (load n is the
n-th `RUN` line).

| | main (10762bb5) | fix (14ea4174) |
|---|---|---|
| loads with soft lockups on node0 | 3 of 4 | 0 of 4 |
| peak requests received but not answered | 1.1k to 69k | 157k to 882k |
| responses/s received by the clients | 0.7k to 99.6k | 3.8k to 6.9k |
| `bpool_lock_miss_cycles` | 0.4G to 1161G | 2.5M to 2.9M |

The 3 loads of main with soft lockups:

| load | reports | longest | where the cores were stuck |
|---|---|---|---|
| 1 | 4 | 47 s | waiting for the pool lock (3), waiting for the socket lock (1) |
| 3 | 6 | 50 s | waiting for the pool lock (6) |
| 5 | 4 | 24 s | waiting for the pool lock (2), waiting for the socket lock (2) |

- All 14 reports come from cores in softirq. 9 were creating a server
  RPC and waited for the pool lock in `homa_pool_get_pages`
  (`homa_rpc_alloc_server -> homa_message_in_init -> homa_pool_alloc_msg
  -> homa_pool_get_pages`). 2 were handling an ICMP error and waited for
  the pool lock in `homa_rpc_abort` (`homa_err_handler_v4 ->
  homa_abort_rpcs -> homa_rpc_abort`). 3 waited for the socket lock, in
  `homa_rpc_alloc_server` (2) and `homa_rpc_reap` (1).
- In this run no report had its RIP in the walk itself. In earlier
  runs with the same settings, 4 of 20 reports did:
  `logs/node0-earlier-walk.dmesg` has one (CPU 9, RIP
  `homa_pool_enqueue+0x40`, the walk at `homa_pool.c:236`).
- Loads 3 and 5 had 82k to 84k `buffer_alloc_failures`: the pool stayed
  full. In load 7 the pool was not full for long (7.6k failures); the
  server completed 99.6k requests/s and had no soft lockups. In earlier
  runs with the same settings, main had soft lockups in 5 of 18 loads,
  and none in the loads where the pool did not stay full. In one of those
  runs (4 loads on freshly booted nodes), the pool of main never stayed
  full and there were no soft lockups at all.
- Load 1: node0 did not answer when `run.sh` read its metrics after the
  load, so the server metrics of load 1 are 0 in `logs/bench.log`.
  `run.sh` now retries that read for up to 5 minutes.
- Soft lockups are the `soft lockup` reports in node0's kernel log after
  the load.
- "Responses/s" is `client_achieved`: responses received by the four
  client processes for requests sent in the 120 s window, divided by
  120 s. The clients sent 38k to 293k requests/s of the 800k/s offered;
  the rest got `EAGAIN` and were dropped (`client_dropped`).
- "Peak requests received but not answered" is the largest of the 1 s
  samples of `requests_received - server_responses_started` on the
  server.
- Metrics are deltas over the load, summed over all cores.

## Setup

| | |
|---|---|
| nodes | 3 CloudLab xl170 (Xeon E5-2640 v4, 20 CPUs, 25 Gbit/s ConnectX-4 Lx): `node0` server at 10.0.1.1, `node1` and `node2` clients |
| kernel | Ubuntu mainline 6.17.8, `mitigations=off` on the kernel command line |
| main | PlatformLab/HomaModule 10762bb5 |
| fix | breakertt/HomaModule `fix/pool-waiters-tail` 14ea4174 (PR #163, on 10762bb5) |
| server | `homa_spin_server`: one socket, 20 threads on cores 0-19, 256-bpage pool (16 MB), 20 us of spinning per request, 100-byte responses |
| clients | four `homa_poisson_client` processes, two on node1 and two on node2, on cores 2-8 and 10-16, one socket per thread; 200k requests/s per process (800k/s total), 1052-byte requests |
| load | 1 s of warm-up, 120 s measured; then light 1 s loads at 600/s until 90% complete (`RECOVER` lines); then the server stops and node0's kernel log is read 30 s later |

## Node configuration

`run.sh setup` does this on each node for each load, and prints one
`# nic` line with the result.

| what | setting | why |
|---|---|---|
| Homa | `cloudlab/bin/config homa <variant>/homa.ko nic rps` of the variant | the standard Homa sysctls for 25 Gbit/s, NIC coalescing `rx-usecs 0 rx-frames 1`, RPS on all cores; also loads the module |
| CPU governor | `performance`, set in sysfs | `config power` sets it with `cpupower`, which is not available for a mainline kernel |
| kernel log | `dmesg -C` | each load counts `soft lockup` lines from an empty log |

## Tools

- `homa_poisson_client.c`: open-loop Poisson client. Each thread has its
  own socket and core, sends requests at exponential gaps and polls
  `recvmsg(MSG_DONTWAIT)` for responses between sends. `-r` is the rate of
  the whole process. `sendmsg` uses `MSG_DONTWAIT`; a request that gets
  `EAGAIN` is counted as `dropped` and not sent again.
- `homa_spin_server.c`: server that spins for a fixed time per request.
- `run.sh`: loads each variant on all nodes, runs the server and the
  clients, and prints one `RUN` line per load with client counts, server
  metrics and the number of soft lockups on node0. When node0 had a soft
  lockup, it saves node0's kernel log as `out/node0-load<n>-<variant>.dmesg`,
  where n counts the `RUN` lines in `run.log`.

## Reproduce

Three xl170 nodes named `node0`, `node1` and `node2` with addresses in
10.0.1.0/24, passwordless `sudo`, and `ssh node0` and `ssh node2` from
`node1` without a password. Run the first block on all three nodes, as
the same user: `run.sh` uses the same `~/pool` path on node0 and node2.
The headers of the Ubuntu mainline 6.17.8 kernel ask for gcc-15, which
Ubuntu 24.04 does not have, so the block builds with gcc-14; with another
kernel, drop the first line and `CC=gcc-14`.

<!-- quickstart -->
```bash
sudo apt-get update && sudo apt-get install -y gcc-14
git clone -b fix-artifact/pool-waiters-tail https://github.com/breakertt/HomaModule.git ~/pool
cd ~/pool
git clone https://github.com/PlatformLab/HomaModule.git main && git -C main checkout 10762bb5
git clone -b fix/pool-waiters-tail https://github.com/breakertt/HomaModule.git fix
for v in main fix; do make -C $v -j20 CC=gcc-14; done
for t in homa_poisson_client homa_spin_server; do gcc -O2 -Wall -Imain -o $t $t.c -lpthread -lm; done
md5sum main/homa.ko fix/homa.ko
```

and on node1 only:

```bash
cd ~/pool && ./run.sh main fix main fix main fix main fix
```

Results go to `~/pool/run.log`. Each load takes about 3 minutes. A
soft-locked node0 recovers by itself once the clients stop; `run.sh`
waits up to 5 minutes for it. Environment variables at the top of
`run.sh` change the workload.
