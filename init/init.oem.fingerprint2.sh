#!/vendor/bin/sh
# xpeng 5.10: the LOS fingerprint start-up (this file's 5.4 version, service
# vendor.hal-fps-sh in init.mmi.rc) with the drivers from vendor_dlkm. xpeng ships with an
# Egis, FPC or Goodix sensor: one driver at a time is loaded and its HAL started, and
# the first whose HAL reports vendor.hw.fingerprint.status=ok stays. Differences
# from the LOS script:
#  - drivers from /vendor_dlkm/lib/modules
#  - a driver that does not load or bind is skipped instead of starting its HAL
#    against no device
#  - the sensor that last worked is tried first (LOS only did that while the
#    current one was known)
#  - with no working sensor, every HAL is stopped and every driver unloaded

script_name=init.oem.fingerprint2
function log {
	echo "<6> $script_name: $*" > /dev/kmsg
}

M=/vendor_dlkm/lib/modules
vendor_list=('egis' 'fpc' 'goodix')
module_list=('rbs_fps_mmi' 'fpc1020_mmi' 'goodix_fod_mmi')
# what each driver creates once bound to its DT node (lahaina-xpeng-fingerprint.dtsi)
node_list=('/dev/esfp0' '/sys/class/fingerprint/fpc1020' '/dev/goodix_fp')
hal_list=('ets_hal' 'fps_hal' 'vendor.goodix_hal')
last_index=2

# the sensor found at the last boot, and the last one that ever worked
persist_fps_id=/mnt/vendor/persist/fps/vendor_id
persist_fps_id2=/mnt/vendor/persist/fps/last_vendor_id

# the HAL sets status to ok (or fail) once it has initialised the sensor
prop_fps_status=vendor.hw.fingerprint.status
prop_fps_ident=vendor.hw.fps.ident
prop_persist_fps=persist.vendor.hardware.fingerprint
FPS_NONE=none
FPS_OK=ok
# status polls of 0.1 s: the Goodix HAL needs over 2 s (the LOS script waited 2 s)
MAX_TIMES=50

# 6.6 (6.6/partitions/odm/etc/init/init.xpeng.fingerprint.rc): hiding the fingerprint feature
# when no sensor works. persist.vendor.hardware.fingerprint lives on /data (gone after a factory
# reset) and the detection below ends after zygote-start, so init gets the last result from the
# persist partition instead: "init.oem.fingerprint2.sh last" (run before zygote) only sets
# vendor.fingerprint.last to it. A detection that finds nothing while the feature is still
# shown sets vendor.fingerprint.hide=1 (hidden from the next framework start on).
prop_fps_last=vendor.fingerprint.last
prop_fps_hide=vendor.fingerprint.hide
if [ "$1" = last ]; then
	last=$(cat $persist_fps_id 2>/dev/null)
	setprop $prop_fps_last ${last:-unknown}
	exit 0
fi

function find_vendor_index() {
	for i in $(seq 0 $last_index); do
		if [ "${vendor_list[i]}" = "$1" ]; then
			return $i
		fi
	done
	return 255
}

function start_hal_service() {
	# $1: vendor index. Returns 0 when the HAL reported ok (driver and HAL stay).
	setprop $prop_fps_status $FPS_NONE
	setprop $prop_fps_ident $FPS_NONE

	if ! insmod $M/${module_list[$1]}.ko; then
		log "${vendor_list[$1]}: insmod ${module_list[$1]} failed"
		return 255
	fi
	for ii in $(seq 1 10); do
		[ -e ${node_list[$1]} ] && break
		sleep 0.1
	done
	if [ ! -e ${node_list[$1]} ]; then
		log "${vendor_list[$1]}: no ${node_list[$1]}, the driver did not bind"
		rmmod ${module_list[$1]}
		return 255
	fi
	# let ueventd finish the node's owner and mode
	sleep 0.2
	setprop $prop_fps_ident ${vendor_list[$1]}

	log "start ${hal_list[$1]}"
	start ${hal_list[$1]}
	for ii in $(seq 1 $MAX_TIMES); do
		sleep 0.1
		if [ "$(getprop $prop_fps_status)" != $FPS_NONE ]; then
			break
		fi
	done

	fps_status=$(getprop $prop_fps_status)
	log "${vendor_list[$1]}: HAL status $fps_status"
	if [ "$fps_status" = $FPS_OK ]; then
		setprop $prop_persist_fps ${vendor_list[$1]}
		echo ${vendor_list[$1]} > $persist_fps_id
		return 0
	fi

	stop ${hal_list[$1]}
	sleep 0.1
	rmmod ${module_list[$1]}
	sleep 0.1
	return 255
}

fps_vendor=$(cat $persist_fps_id 2>/dev/null)
if [ -n "$fps_vendor" ] && [ "$fps_vendor" != $FPS_NONE ]; then
	echo $fps_vendor > $persist_fps_id2
fi
fps_vendor2=$(cat $persist_fps_id2 2>/dev/null)
log "FPS vendor (last boot): ${fps_vendor:-$FPS_NONE}, last working: ${fps_vendor2:-$FPS_NONE}"

first=255
if [ -n "$fps_vendor2" ] && [ "$fps_vendor2" != $FPS_NONE ]; then
	find_vendor_index $fps_vendor2
	first=$?
fi
if [ $first != 255 ]; then
	start_hal_service $first && exit 0
fi
for i in $(seq 0 $last_index); do
	[ $i = $first ] && continue
	start_hal_service $i && exit 0
done

log "no working fingerprint sensor"
setprop $prop_fps_ident $FPS_NONE
setprop $prop_persist_fps $FPS_NONE
echo $FPS_NONE > $persist_fps_id
[ "$(getprop $prop_fps_last)" = $FPS_NONE ] || setprop $prop_fps_hide 1
