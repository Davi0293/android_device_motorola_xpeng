#!/usr/bin/env bash
# Auto-apply the AOSPA calcite source patches required by motorola/xpeng.
# For each patch, checks whether the target source already contains the fix
# (either fixed upstream or previously applied) and skips it if so.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOP="${1:-${ANDROID_BUILD_TOP:-$(cd "$SCRIPT_DIR/../../../.." && pwd)}}"
QUIET="${XPENG_PATCHES_QUIET:-0}"

applied=0
skipped=0
warned=0

log() {
    [ "$QUIET" = "1" ] || echo "[xpeng-patches] $*"
}

# Return 0 if an Android.bp module block with `name: "<mod>"` contains `vendor_available: true`.
bp_module_has_vendor_available() {
    local file="$1"
    local mod="$2"
    [ -f "$file" ] || return 1
    awk -v target="\"$mod\"" '
        /^[[:space:]]*name:[[:space:]]*/ && index($0, target) { in_mod = 1; next }
        in_mod && /^[[:space:]]*vendor_available:[[:space:]]*true/ { found = 1; exit }
        in_mod && /^\}/ { in_mod = 0 }
        END { exit(found ? 0 : 1) }
    ' "$file"
}

is_already_fixed() {
    local patch_name="$1"
    local repo="$2"

    case "$patch_name" in
        google-highway-vendor-variant.patch)
            bp_module_has_vendor_available "$repo/Android.bp" "libhwy"
            ;;
        skia-vendor-variant.patch)
            bp_module_has_vendor_available "$repo/Android.bp" "libskia_skcms"
            ;;
        xmp-toolkit-vendor-variant.patch)
            bp_module_has_vendor_available "$repo/Android.bp" "zuid_md5" &&
                bp_module_has_vendor_available "$repo/Android.bp" "xmp_toolkit_sdk"
            ;;
        recovery-volume-headers.patch)
            [ -f "$repo/volume_manager/PublicVolume.cpp" ] &&
                grep -qE '^[[:space:]]*#include[[:space:]]*<algorithm>' "$repo/volume_manager/PublicVolume.cpp" &&
                [ -f "$repo/volume_manager/include/volume_manager/VolumeManager.h" ] &&
                grep -qE '^[[:space:]]*#include[[:space:]]*<vector>' "$repo/volume_manager/include/volume_manager/VolumeManager.h"
            ;;
        system-vold-algorithm-header.patch)
            [ -f "$repo/model/PublicVolume.cpp" ] &&
                grep -qE '^[[:space:]]*#include[[:space:]]*<algorithm>' "$repo/model/PublicVolume.cpp"
            ;;
        lineage-relative-kernel-out.patch)
            [ -f "$repo/config/BoardConfigKernel.mk" ] &&
                ! grep -q 'ifeq (\$(OUT_DIR_PREFIX),out)' "$repo/config/BoardConfigKernel.mk"
            ;;
        lineage-kernel-header-generation.patch)
            [ -f "$repo/build/soong/generator/generator.go" ] &&
                ! grep -q '\.Sbox(genDir, manifestPath)' "$repo/build/soong/generator/generator.go" &&
                [ -f "$repo/tools/clean_headers.sh" ] &&
                grep -q 'usr/include/asm' "$repo/tools/clean_headers.sh" &&
                grep -q 'linux/swab\.h' "$repo/tools/clean_headers.sh" &&
                [ -f "$repo/build/soong/Android.bp" ] &&
                grep -q 'bionic/libc/kernel/tools/\*\.py' "$repo/build/soong/Android.bp"
            ;;
        qcom-vibrator-memory-header.patch)
            [ -f "$repo/aidl/VibratorSelector/VibratorSelector.h" ] &&
                grep -qE '^[[:space:]]*#include[[:space:]]*<memory>' "$repo/aidl/VibratorSelector/VibratorSelector.h"
            ;;
        qcom-display-config-mutex-header.patch)
            [ -f "$repo/services/config/src/device_impl.h" ] &&
                grep -qE '^[[:space:]]*#include[[:space:]]*<mutex>' "$repo/services/config/src/device_impl.h"
            ;;
        qcom-ipacm-vector-header.patch)
            [ -f "$repo/ipacm/inc/IPACM_OffloadManager.h" ] &&
                grep -qE '^[[:space:]]*#include[[:space:]]*<vector>' "$repo/ipacm/inc/IPACM_OffloadManager.h"
            ;;
        qcom-st-hal-extern-dbg-trace.patch)
            [ -f "$repo/sound_trigger_hw.h" ] &&
                ! grep -qE '^int[[:space:]]+dbg_trace_max_lab_reads;' "$repo/sound_trigger_hw.h" &&
                [ -f "$repo/sound_trigger_hw.c" ] &&
                grep -qE '^int[[:space:]]+dbg_trace_max_lab_reads;' "$repo/sound_trigger_hw.c"
            ;;
        qcom-wlan-qcwcn-forward-decls.patch)
            [ -f "$repo/qcwcn/wpa_supplicant_8_lib/driver_cmd_nl80211_common.h" ] &&
                ! grep -qE '^struct[[:space:]]+wpa_driver_nl80211_data[[:space:]]*\*drv;' "$repo/qcwcn/wpa_supplicant_8_lib/driver_cmd_nl80211_common.h" &&
                ! grep -qE '^struct[[:space:]]+i802_bss[[:space:]]*\*bss;' "$repo/qcwcn/wpa_supplicant_8_lib/driver_cmd_nl80211_common.h"
            ;;
        soong-build-gogc.patch)
            [ -f "$repo/ui/build/soong.go" ] &&
                grep -q 'SOONG_BUILD_GOGC' "$repo/ui/build/soong.go"
            ;;
        libion-dmabufheap-fallback.patch)
            [ -f "$repo/ion_legacy.c" ] &&
                grep -q 'ION_VERSION_DMABUF_HEAP' "$repo/ion_legacy.c"
            ;;
        codec2-dmabuf-usage-fallback.patch)
            [ -f "$repo/media/codec2/vndk/C2Store.cpp" ] &&
                grep -q 'usageInfo->m.heapName\[0\]' "$repo/media/codec2/vndk/C2Store.cpp"
            ;;
        qcom-audio-wfd-proxy-policy.patch)
            [ -f "$repo/configs/common/audio_policy_configuration.xml" ] &&
                grep -q 'AUDIO_DEVICE_OUT_PROXY' "$repo/configs/common/audio_policy_configuration.xml"
            ;;
        qcom-audio-dolby-effects.patch)
            [ -f "$repo/configs/lahaina/audio_effects.xml" ] &&
                grep -q 'libswdap.so' "$repo/configs/lahaina/audio_effects.xml"
            ;;
        qcom-power-quiet-adpf.patch)
            [ -f "$repo/PowerHintSession.cpp" ] &&
                grep -q 'sCpuBoostUnsupported' "$repo/PowerHintSession.cpp"
            ;;
        paranoid-settings-per-app-refresh-rate.patch)
            [ -f "$repo/src/co/aospa/settings/display/RefreshRateSettings.java" ] &&
                grep -q 'ACTION_PER_APP_REFRESH_RATE' "$repo/src/co/aospa/settings/display/RefreshRateSettings.java"
            ;;
        frameworks-base-phonewindowmanager-keyevent-cast.patch)
            [ -f "$repo/services/core/java/com/android/server/policy/PhoneWindowManager.java" ] &&
                grep -q 'KeyEvent volEvent = (KeyEvent) msg\.obj;' "$repo/services/core/java/com/android/server/policy/PhoneWindowManager.java"
            ;;
        *)
            return 1
            ;;
    esac
}

apply_one() {
    local rel_repo="$1"
    local patch_name="$2"
    local repo="$TOP/$rel_repo"
    local patch_file="$SCRIPT_DIR/$patch_name"

    if [ ! -d "$repo" ]; then
        skipped=$((skipped + 1))
        return 0
    fi
    if [ ! -f "$patch_file" ]; then
        log "WARN: missing patch file $patch_name"
        warned=$((warned + 1))
        return 0
    fi

    if is_already_fixed "$patch_name" "$repo"; then
        skipped=$((skipped + 1))
        return 0
    fi

    if git -C "$repo" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
        skipped=$((skipped + 1))
        return 0
    fi

    if git -C "$repo" apply --check "$patch_file" >/dev/null 2>&1; then
        if git -C "$repo" apply "$patch_file"; then
            log "applied $patch_name -> $rel_repo"
            applied=$((applied + 1))
        else
            log "WARN: failed applying $patch_name -> $rel_repo"
            warned=$((warned + 1))
        fi
    else
        log "WARN: $patch_name does not apply cleanly to $rel_repo (upstream changed?); skipping"
        warned=$((warned + 1))
    fi
}

apply_one "external/google-highway"                    "google-highway-vendor-variant.patch"
apply_one "external/skia"                              "skia-vendor-variant.patch"
apply_one "external/XMP-Toolkit-SDK"                   "xmp-toolkit-vendor-variant.patch"
apply_one "system/vold"                                "system-vold-algorithm-header.patch"
apply_one "hardware/qcom/display"                      "qcom-display-config-mutex-header.patch"
apply_one "hardware/qcom/display"                      "qcom-display-membuf-no-export-import.patch"
apply_one "vendor/qcom/opensource/data-ipa-cfg-mgr-legacy" "qcom-ipacm-vector-header.patch"
apply_one "hardware/qcom/wlan"                         "qcom-wlan-qcwcn-forward-decls.patch"
apply_one "build/soong"                                "soong-build-gogc.patch"
apply_one "system/memory/libion"                       "libion-dmabufheap-fallback.patch"
apply_one "frameworks/av"                              "codec2-dmabuf-usage-fallback.patch"
apply_one "hardware/qcom/bootctrl"                     "qcom-bootctrl-split-lun-slots.patch"
apply_one "vendor/qcom/opensource/audio-hal/primary-hal" "qcom-audio-wfd-proxy-policy.patch"
apply_one "vendor/qcom/opensource/audio-hal/primary-hal" "qcom-audio-dolby-effects.patch"
apply_one "vendor/qcom/opensource/power"               "qcom-power-quiet-adpf.patch"
apply_one "packages/apps/ParanoidSettings"             "paranoid-settings-per-app-refresh-rate.patch"
apply_one "frameworks/base"                            "frameworks-base-phonewindowmanager-keyevent-cast.patch"

if [ "$applied" -gt 0 ] || [ "$warned" -gt 0 ]; then
    log "done: applied=$applied skipped=$skipped warnings=$warned"
else
    log "all $skipped patches already applied or fixed upstream"
fi
