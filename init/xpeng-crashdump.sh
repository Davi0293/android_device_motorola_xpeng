#!/vendor/bin/sh
# Saves devcoredump entries (Wi-Fi firmware RDDM dumps from cnss2, remoteproc coredumps) to
# /data/vendor/ssrdump before the kernel drops them (5 minutes). Only runs on kernels that
# collect dumps (qcom_ramdump.enable_dump_collection=1, set by debug-xpeng.config).
[ "$(cat /sys/module/qcom_ramdump/parameters/enable_dump_collection 2>/dev/null)" = "1" ] || exit 0
out=/data/vendor/ssrdump
mkdir -p "$out"
while true; do
    for d in /sys/class/devcoredump/devcd*; do
        [ -e "$d/data" ] || continue
        dev=$(basename "$(readlink "$d/failing_device")")
        f="$out/$(date +%Y%m%d-%H%M%S)-${dev:-unknown}.elf"
        cat "$d/data" > "$f" && echo 1 > "$d/data"
        echo "xpeng-crashdump: saved $f ($(wc -c < "$f") bytes)" > /dev/kmsg
    done
    # keep the newest 6
    ls -t "$out"/*.elf 2>/dev/null | tail -n +7 | while read -r old; do rm -f "$old"; done
    sleep 5
done
