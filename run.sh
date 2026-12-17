#!/bin/bash
# Overload a Homa server with equal-length requests until its receive
# buffer pool fills, and check the server for soft lockups. Three
# CloudLab xl170 nodes: node0 is the server, node1 and node2 the clients.
# Run on node1.
#
#   run.sh <variant> ...       one module load per variant, in order
# The driver calls these on each node (as root):
#   run.sh setup <variant>     load $R/<variant>/homa.ko, print a "# nic" line
#   run.sh metrics             /proc/net/homa_metrics summed over cores
#   run.sh sample <n>          n times, 1 s apart: requests received but not
#                              yet answered (requests_received -
#                              server_responses_started)
#
# Each load: start homa_spin_server on node0, then for each rate in RATES
# run the CLIENTS processes for DUR seconds, then probe recovery with a
# light load, stop the server and read node0's kernel log. A variant is a
# directory under $R that holds a built HomaModule tree.
set -uo pipefail
R=${R:-$(cd "$(dirname "$0")" && pwd)}
SERVER=${SERVER:-node0} SIP=${SIP:-10.0.1.1}
SRV_CORES=${SRV_CORES:-0-19}            # 20 server threads
SVC=${SVC:-20}                          # service time per request (us)
QBYTES=${QBYTES:-1052}                  # request length
RATES=${RATES:-200000}                  # per client process
# One client process per entry, <host>:<cores>; "local" runs on this node.
# run.sh also loads the variant on each other host it names.
CLIENTS=${CLIENTS:-local:2-8 local:10-16 node2:2-8 node2:10-16}
DUR=${DUR:-120}
LIGHT=${LIGHT:-600}                     # recovery probe rate (requests/s); 0: none
BPAGES=${BPAGES:-256}                   # server receive pool, in 64 KB bpages
LOG=${LOG:-$R/run.log}

metrics() { awk '{s[$1]+=$2} END {for (m in s) print m, s[m]}' /proc/net/homa_metrics; }
# Run a command on node0. A server that is soft-locked may not answer for
# a while, so try for up to 5 minutes.
srv() {
	for i in 1 2 3 4 5; do
		timeout 60 ssh "$SERVER" "$1" && return
	done
	echo unreachable
}
# Soft lockups in node0's kernel log.
lockups() { srv "sudo dmesg | grep -c 'soft lockup'; true"; }
get() { awk -v m="$2" '$1==m {print $2; f=1} END {if (!f) print 0}' <<<"$1"; }

case "${1:-}" in
metrics) metrics; exit 0 ;;
sample)
	for i in $(seq "$2"); do
		m=$(metrics); echo $(( $(get "$m" requests_received) - $(get "$m" server_responses_started) ))
		sleep 1
	done
	exit 0 ;;
esac
if [ "${1:-}" = setup ]; then
	v=$2
	pkill -x homa_spin_serve; pkill -x homa_poisson_cl; sleep 1
	dmesg -C
	# The node settings of the soft-lockup runs: upstream's cloudlab/bin/config
	# (Homa sysctls for the link speed, NIC coalescing, RPS), governor
	# performance. config homa also does the rmmod/insmod.
	python3 "$R/$v/cloudlab/bin/config" homa "$R/$v/homa.ko" nic rps >/dev/null || exit 1
	for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo performance >"$g"; done
	possible=$(cat /sys/devices/system/cpu/possible)
	echo "# nic $(hostname -s): variant=$v ko_md5=$(md5sum "$R/$v/homa.ko" | cut -c1-12)" \
	     "kernel=$(uname -r) cpus_possible=$possible online=$(nproc)" \
	     "gov=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)" \
	     "homa:$(sysctl -n net.homa.link_mbps net.homa.unsched_bytes net.homa.max_incoming net.homa.max_gso_size | paste -sd,)" \
	     "coalesce=$(ethtool -c $(ip -br -4 a | awk '/10\.0\.1\./{print $1}') | awk '/^rx-usecs:/{u=$2} /^rx-frames:/{f=$2} END{print u "/" f}')" \
	     "rps=$(cat /sys/class/net/$(ip -br -4 a | awk '/10\.0\.1\./{print $1}')/queues/rx-0/rps_cpus)"
	exit 0
fi

mkdir -p "$(dirname "$LOG")"
# The server and every other client host; each needs the same $R.
HOSTS="$SERVER $(for e in $CLIENTS; do [ "${e%%:*}" = local ] || echo "${e%%:*}"; done | sort -u)"
# Number the loads on from those already in $LOG.
n=$(grep -c "^RUN" "$LOG" 2>/dev/null)
for v in "$@"; do
	for h in $HOSTS; do
		ssh "$h" "sudo R=$R bash $R/run.sh setup $v" | tee -a "$LOG"
		[ "${PIPESTATUS[0]}" = 0 ] || { echo "setup failed on $h" | tee -a "$LOG"; exit 1; }
	done
	sudo R="$R" bash "$R/run.sh" setup "$v" | tee -a "$LOG"
	[ "${PIPESTATUS[0]}" = 0 ] || { echo "setup failed on this node" | tee -a "$LOG"; exit 1; }
	ssh "$SERVER" "sudo nohup $R/homa_spin_server -p 4000 -c $SRV_CORES -t $SVC -b $BPAGES" \
		">/tmp/homa_spin_server.log 2>&1 </dev/null &"
	sleep 2
	ssh "$SERVER" "pgrep -x homa_spin_serve >/dev/null" || { echo "server did not start" | tee -a "$LOG"; exit 1; }
	for rate in $RATES; do
		b=$(ssh "$SERVER" "sudo bash $R/run.sh metrics")
		timeout $((DUR + 60)) ssh "$SERVER" "sudo bash $R/run.sh sample $((DUR + 3))" >/tmp/pool-unanswered.txt &
		for e in $CLIENTS; do
			cmd="sudo $R/homa_poisson_client -s $SIP -p 4000 -r $rate -c ${e#*:} -q $QBYTES -w 1 -d $DUR"
			if [ "${e%%:*}" = local ]; then $cmd; else ssh "${e%%:*}" "$cmd"; fi | grep ^summary &
		done >/tmp/pool-client.txt
		wait
		a=$(srv "sudo bash $R/run.sh metrics")
		line="RUN $v rate=$rate clients=$(wc -w <<<"$CLIENTS") bpages=$BPAGES"
		for k in sent done achieved lost dropped; do
			line="$line client_$k=$(grep -o " $k=[0-9]*" /tmp/pool-client.txt | cut -d= -f2 | awk '{s+=$1} END {print s+0}')"
		done
		for m in requests_received buffer_alloc_failures bpool_lock_misses bpool_lock_miss_cycles dropped_data_no_bufs server_rpc_discards; do
			line="$line $m=$(( $(get "$a" $m) - $(get "$b" $m) ))"
		done
		line="$line peak_unanswered=$(sort -n /tmp/pool-unanswered.txt | tail -1)"
		lock=$(lockups)
		echo "$line soft_lockups=${lock:-unreachable}" | tee -a "$LOG"
		[ "${lock:-unreachable}" = unreachable ] && exit 1
	done
	# Recovery: light 1 s loads until 90% of them complete (60 s at most).
	# With LIGHT=0 the server is stopped at once, with the waiting list full.
	for t in $(seq $((LIGHT > 0 ? 60 : 0))); do
		got=$(sudo "$R/homa_poisson_client" -s "$SIP" -p 4000 -r "$LIGHT" -c 2-7 -q "$QBYTES" -w 0 -d 1 |
		      grep -o " achieved=[0-9]*" | cut -d= -f2)
		[ "${got:-0}" -ge $((LIGHT * 9 / 10)) ] && break
	done
	[ "$LIGHT" -gt 0 ] && echo "RECOVER $v light=$LIGHT seconds=$t achieved=${got:-0}" | tee -a "$LOG"
	ssh "$SERVER" "sudo pkill -x homa_spin_serve"; sleep 30
	# The next setup clears the kernel log, so read it once more after the
	# server has closed its socket. The watchdog reports a soft lockup only
	# after a CPU is stuck for 20 s.
	lock=$(lockups)
	echo "END $v soft_lockups=${lock:-unreachable}" | tee -a "$LOG"
	[ "${lock:-unreachable}" = unreachable ] && exit 1
	n=$((n + 1))
	[ "$lock" -gt 0 ] && mkdir -p "$R/out" && ssh "$SERVER" "sudo dmesg" >"$R/out/node0-load$n-$v.dmesg"
done
