#!/vendor/bin/sh
#
# Discover xpeng (SM8350) thermal cooling_device indices and publish them to
# vendor.thermal.*_cooling_index for RedMagic OS 12 thermal/cube services,
# and ensure RedMagic sysfs/procfs bridge nodes are writable by system.

for d in /sys/class/thermal/cooling_device*; do
    [ -r "$d/type" ] || continue
    idx="${d##*cooling_device}"
    t="$(cat "$d/type" 2>/dev/null)"
    case "$t" in
        cpufreq-cpu0) setprop vendor.thermal.cpu0_cooling_index "$idx" ;;
        cpufreq-cpu4) setprop vendor.thermal.cpu4_cooling_index "$idx" ;;
        cpufreq-cpu7) setprop vendor.thermal.cpu7_cooling_index "$idx" ;;
        gpu)          setprop vendor.thermal.gpu_cooling_index "$idx" ;;
    esac
done

for p in \
    /sys/class/qcom-battery/battery_charging_enabled \
    /sys/class/qcom-battery/charge_mode \
    /sys/class/qcom-battery/cis_level \
    /sys/class/qcom-battery/enable_otg \
    /sys/bus/platform/devices/soc:gpio_keys/GamekeyStatus \
    /sys/kernel/fan/fan_enable \
    /sys/kernel/fan/fan_speed_level \
    /sys/kernel/ifas/cpu_* \
    /sys/nbia/* \
    /sys/zte/throttle_boost \
    /sys/class/leds/aw22xxx_led/* \
    /sys/class/leds/cs_press_*/* \
    /sys/class/leds/sar*/* \
    /sys/class/leds/skey*/* \
    /sys/module/zte_misc/parameters/* \
    /proc/touchscreen/* \
    /proc/driver/lcd_*; do
    [ -e "$p" ] || continue
    chown system:system "$p" 2>/dev/null
    chmod 0664 "$p" 2>/dev/null
done
