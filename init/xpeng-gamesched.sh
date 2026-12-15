#!/vendor/bin/sh
# Place foreground Unity/Unreal game main threads on the WALT pipeline (CPUs 4-7)
# while the gaming or performance thermal profile is active.
W=/proc/sys/walt
TOP=/dev/cpuset/top-app/cgroup.procs
off() { echo 0 > $W/sched_heavy_nr; echo 0 > $W/sched_pipeline_special; }
if [ "$1" = off ]; then off; exit 0; fi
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
