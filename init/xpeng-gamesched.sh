#!/vendor/bin/sh
# xpeng 6.6: game thread placement (6.6/port-notes/perf/PERF-6.6.md, "CPU placement for games"). Runs while the active
# thermal profile is gaming or performance (init.xpeng66.power.rc starts and stops it on vendor.xpeng.thermal_active).
# Every 3 s it looks for a game engine's main thread in the foreground (top-app) processes: Unity "UnityMain", Unreal
# "GameThread". Found: that thread becomes WALT's pipeline special task (slot 0, pinned to the prime core) and the auto
# pipeline gives the next heaviest top-app threads a big core each (sched_heavy_nr 3; CPUs 4-7, sched_pipeline_cpus,
# written by this script at its first start). Not found (another engine, no game in front): the pipeline stays off, the stock placement.
# Measured with tools/k66/perf/gamesim (logs/perf/pipe2): +8.8 % frames uncapped, 6.8 % -> 0 % missed frames at a
# 60 fps edge load, frame-time tails unchanged; the auto pipeline WITHOUT the main thread named made the tails worse,
# so nothing is enabled for unknown engines. While a game is found it re-checks only that its thread still exists
# and its process is still in front (a cheap test), then sleeps.
# "xpeng-gamesched.sh off" (service vendor.xpeng-gamesched-off): pipeline off and exit. All WALT writes are made here,
# in this domain (the nodes are labelled proc; QCOM's boot-script domain writes them, init's vendor_init does not).
W=/proc/sys/walt
TOP=/dev/cpuset/top-app/cgroup.procs
off() { echo 0 > $W/sched_heavy_nr; echo 0 > $W/sched_pipeline_special; }
if [ "$1" = off ]; then off; exit 0; fi
# the pipeline CPUs (4-7): the node takes one write per boot; harmless while no pipeline is requested
[ "$(cat $W/sched_pipeline_cpus)" = 240 ] || echo 240 > $W/sched_pipeline_cpus
trap 'off; exit 0' TERM INT
cur=; pid=
while :; do
	if [ -n "$cur" ] && [ -e /proc/$pid/task/$cur ] && grep -qx "$pid" $TOP; then
		sleep 3
		continue
	fi
	t=
	for p in $(cat $TOP); do
		f=$(grep -lxE "UnityMain|GameThread" /proc/$p/task/*/comm 2>/dev/null | head -n 1)
		if [ -n "$f" ]; then
			t=${f#/proc/$p/task/}; t=${t%/comm}; pid=$p
			break
		fi
	done
	if [ -n "$t" ]; then
		if [ "$t" != "$cur" ]; then
			echo $t > $W/sched_pipeline_special && echo 3 > $W/sched_heavy_nr
			echo "xpeng-gamesched: $(cat /proc/$pid/cmdline 2>/dev/null | tr '\0' ' ' | cut -d' ' -f1) thread $t ($(cat /proc/$pid/task/$t/comm 2>/dev/null)) -> prime, pipeline on" > /dev/kmsg
		fi
		cur=$t
	else
		if [ -n "$cur" ]; then
			off
			echo "xpeng-gamesched: game left the foreground, pipeline off" > /dev/kmsg
		fi
		cur=; pid=
	fi
	sleep 3
done
