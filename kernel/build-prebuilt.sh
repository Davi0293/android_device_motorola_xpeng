#!/bin/bash
#
# SPDX-FileCopyrightText: The xpeng port contributors
# SPDX-License-Identifier: Apache-2.0
#
# Builds the xpeng 6.6 GKI kernel, its external modules and device trees from
# kernel/motorola/xpeng{,-modules,-devicetrees} and stages them as the prebuilt
# kernel directory the AOSPA build consumes (BoardConfig.mk, KERNEL_PREBUILT_DIR):
#
#   device/motorola/xpeng-kernel/
#     Image  System.map  .config  Module.symvers
#     dtbs/lahaina-moto-base-v2.1.dtb  dtbs/dtbo.img
#     vendor_ramdisk/*.ko   first-stage + recovery modules and their dependencies
#     vendor_dlkm/*.ko      every module first-stage init doesn't load (recovery-only ones are in both)
#     kernel-headers/       uapi headers (kernel + techpacks) for the source-built HALs
#     Android.bp            kernel header libraries (qti_kernel_headers, ...)
#
# It does what LineageOS' kernel.mk did for the PixelOS build (same defconfig and
# fragments, same external module steps, same dtb/dtbo selection).
#
# Usage (from the top of the tree, any shell; no lunch needed):
#   device/motorola/xpeng/kernel/build-prebuilt.sh            incremental build + stage
#   CLEAN=1 device/motorola/xpeng/kernel/build-prebuilt.sh    rebuild from scratch
# Env: KERNEL_OUT (object dir, default out/kernel-xpeng), KERNEL_PREBUILT_DIR,
#      JOBS (default nproc), LTO (default: whatever the fragments select).

set -euo pipefail

TOP=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)
DEV=$TOP/device/motorola/xpeng
KSRC=$TOP/kernel/motorola/xpeng
MODROOT=$TOP/kernel/motorola/xpeng-modules
KOUT=${KERNEL_OUT:-$TOP/out/kernel-xpeng}
DEST=${KERNEL_PREBUILT_DIR:-$TOP/device/motorola/xpeng-kernel}
CLANG=$TOP/prebuilts/clang/host/linux-x86/clang-r547379/bin
JOBS=${JOBS:-$(nproc)}

die() { echo "build-prebuilt: ERROR: $*" >&2; exit 1; }
log() { echo "build-prebuilt: $*"; }

for d in "$KSRC" "$MODROOT" "$TOP/kernel/motorola/xpeng-devicetrees" "$CLANG"; do
    [ -d "$d" ] || die "missing $d (lunch aospa_xpeng once so barista syncs the kernel repos)"
done

# Kept in sync with what BoardConfig.mk used for the LineageOS kernel.mk build.
FRAGMENTS=(
    vendor/lahaina_perf.config
    vendor/ext_config/moto-lahaina.config
    vendor/ext_config/moto-lahaina-xpeng.config
    vendor/ext_config/release-lahaina-xpeng.config
)
# EXTRA_FRAGMENTS="a.config b.config" (paths under arch/arm64/configs) are merged after
# those, e.g. vendor/ext_config/diag-lockup-xpeng.config for a diagnostic kernel (give it
# its own KERNEL_OUT so the release objects stay).
read -ra extra_fragments <<< "${EXTRA_FRAGMENTS:-}"
FRAGMENTS+=("${extra_fragments[@]}")
EXT_MODULES=(
    01-utags 03-rproc-boot 04-regpd 05-sys-temp 06-data 07-wlan 08-bt
    09-ext-display 10-audio 11-display 12-backlight 13-touch 14-charger
    15-nfc 16-fastrpc 17-kgsl 18-securemsm 19-video 20-synx-cvp 21-camera
    22-fingerprint 23-pstore 24-redmagic
)
DTB=vendor/qcom/lahaina-moto-base-v2.1.dtb
DTBO_CFG=$DEV/configs/kernel/dtbo.cfg

export PATH=$CLANG:$PATH
MAKEVARS=(ARCH=arm64 LLVM=1 LLVM_IAS=1 O="$KOUT" KCFLAGS=-D__ANDROID_COMMON_KERNEL__)
[ -n "${LTO:-}" ] && MAKEVARS+=(LTO="$LTO")
kmake() { make -C "$KSRC" "${MAKEVARS[@]}" -j"$JOBS" "$@" </dev/null; }

[ "${CLEAN:-0}" = 1 ] && { log "removing $KOUT"; rm -rf "$KOUT"; }
mkdir -p "$KOUT"

# --- config -----------------------------------------------------------------
# Regenerated when a fragment or the defconfig is newer than the last merge, or the
# fragment list changed (the stamp holds it).
STAMP=$KOUT/.xpeng-config-stamp
need_config=0
[ -f "$KOUT/.config" ] && [ -f "$STAMP" ] || need_config=1
[ "$(cat "$STAMP" 2>/dev/null)" = "${FRAGMENTS[*]}" ] || need_config=1
for f in gki_defconfig "${FRAGMENTS[@]}"; do
    [ "$KSRC/arch/arm64/configs/$f" -nt "$STAMP" ] 2>/dev/null && need_config=1
done
if [ $need_config = 1 ]; then
    log "configuring: gki_defconfig + ${FRAGMENTS[*]}"
    kmake gki_defconfig
    ( cd "$KSRC" && KCONFIG_CONFIG="$KOUT/.config" scripts/kconfig/merge_config.sh -m -O "$KOUT" \
        "$KOUT/.config" "${FRAGMENTS[@]/#/arch/arm64/configs/}" )
    kmake olddefconfig
    echo "${FRAGMENTS[*]}" > "$STAMP"
fi

# --- kernel, dtbs, in-tree modules -------------------------------------------
log "building Image, dtbs, modules"
kmake Image dtbs modules

MODSTAGE=$KOUT/.xpeng-modules
rm -rf "$MODSTAGE"
kmake INSTALL_MOD_PATH="$MODSTAGE" INSTALL_MOD_STRIP=1 modules_install

# --- external modules (xpeng/build/NN-*, see xpeng/build/xpeng.mk) -----------
# M= is relative to the kernel source, as kernel.mk passed it. Because M=../xpeng-modules/...
# with O=$KOUT writes build artifacts to $(dirname "$KOUT")/xpeng-modules (shared between
# out/kernel-xpeng and out/kernel-xpeng-debug), wipe that directory whenever kernel.release
# changes so release and debug builds never inherit stale .ko files with mismatched vermagic.
KREL=$(cat "$KOUT/include/config/kernel.release")
EXT_OUT=$(dirname "$(cd "$KOUT" && pwd)")/xpeng-modules
EXT_STAMP=$EXT_OUT/.xpeng-krel-stamp
EXT_KEY="$(cd "$KOUT" && pwd)|$KREL"
if [ "${CLEAN:-0}" = 1 ] || [ "$(cat "$EXT_STAMP" 2>/dev/null || true)" != "$EXT_KEY" ]; then
    log "cleaning external module build dir $EXT_OUT (target: $EXT_KEY)"
    rm -rf "$EXT_OUT"
fi
rpath=$(python3 -c 'import os,sys; print(os.path.relpath(sys.argv[1], sys.argv[2]))' "$MODROOT" "$KSRC")
for step in "${EXT_MODULES[@]}"; do
    log "external modules: $step"
    m=(make -C "$MODROOT/xpeng/build/$step" M="$rpath/xpeng/build/$step" KERNEL_SRC="$KSRC"
       OUT_DIR="$KOUT" "${MAKEVARS[@]}" -j"$JOBS")
    "${m[@]}" </dev/null
    "${m[@]}" INSTALL_MOD_PATH="$MODSTAGE" INSTALL_MOD_STRIP=1 modules_install </dev/null
done
mkdir -p "$EXT_OUT"
echo "$EXT_KEY" > "$EXT_STAMP"

# --- stage --------------------------------------------------------------------
log "staging into $DEST"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
rm -rf "$DEST/vendor_ramdisk" "$DEST/vendor_dlkm" "$DEST/dtbs"
mkdir -p "$DEST/vendor_ramdisk" "$DEST/vendor_dlkm" "$DEST/dtbs"

cp "$KOUT/arch/arm64/boot/Image" "$KOUT/System.map" "$KOUT/Module.symvers" "$DEST/"
cp "$KOUT/.config" "$DEST/.config"

# Device trees: the base dtb (TARGET_DTB_LIST_WILDCARD) and the board overlay (dtbo.cfg).
cp "$KOUT/arch/arm64/boot/dts/$DTB" "$DEST/dtbs/"
python3 "$TOP/system/libufdt/utils/src/mkdtboimg.py" cfg_create "$DEST/dtbs/dtbo.img" "$DTBO_CFG" \
    -d "$KOUT/arch/arm64/boot/dts"

# Modules: flatten, reject duplicate names, verify vermagic, split by the device's module lists.
mkdir -p "$TMP/lib/modules/0.0"
find "$MODSTAGE/lib/modules" -type f -name '*.ko' > "$TMP/all"
dups=$(xargs -a "$TMP/all" -n1 basename | sort | uniq -d)
[ -z "$dups" ] || die "duplicate module names: $dups"
MODINFO=$(PATH="$PATH:/usr/sbin:/sbin" command -v modinfo) || die "modinfo not found"
bad_vermagic=$(while IFS= read -r ko; do
    vm=$("$MODINFO" -F vermagic "$ko")
    case "$vm" in
        "$KREL "*) ;;
        *) printf '%s (%s)\n' "$(basename "$ko")" "$vm" ;;
    esac
done < "$TMP/all")
[ -z "$bad_vermagic" ] || die "vermagic mismatch (expected $KREL):
$bad_vermagic"
xargs -a "$TMP/all" cp -t "$TMP/lib/modules/0.0/"
depmod -b "$TMP" 0.0
python3 - "$TMP/lib/modules/0.0" "$DEV" "$DEST" <<'EOF'
import os, shutil, sys
mods, dev, dest = sys.argv[1:]
deps = {}
for line in open(os.path.join(mods, "modules.dep")):
    m, _, d = line.partition(":")
    deps[os.path.basename(m)] = [os.path.basename(x) for x in d.split()]
def names(f):
    return [l.strip() for l in open(os.path.join(dev, f)) if l.strip() and not l.startswith("#")]
want = names("modules.load.vendor_boot") + names("modules.load.recovery")
missing = sorted({m for m in want if m not in deps})
if missing:
    sys.exit("build-prebuilt: ERROR: first-stage/recovery modules not built: " + " ".join(missing))
def closure(start):
    seen, todo = set(), list(start)
    while todo:
        m = todo.pop()
        if m not in seen:
            seen.add(m)
            todo.extend(deps[m])
    return seen
# vendor_ramdisk: first-stage and recovery modules with their dependencies. vendor_dlkm: every
# module that first-stage init doesn't load, so recovery-only ones (msm_drm, qmi_helpers,
# pmic_glink...) are in both: second-stage modprobe only sees /vendor_dlkm, and without them
# the display composer had no DRM device.
first = closure(names("modules.load.vendor_boot"))
ramdisk = closure(want)
for m in deps:
    if m in ramdisk:
        shutil.copy2(os.path.join(mods, m), os.path.join(dest, "vendor_ramdisk"))
    if m not in first:
        shutil.copy2(os.path.join(mods, m), os.path.join(dest, "vendor_dlkm"))
absent = [m for m in names("modules.load") if m not in deps]
print(f"build-prebuilt: modules: {len(ramdisk)} vendor_ramdisk, {len(deps) - len(first)} vendor_dlkm")
if absent:
    print("build-prebuilt: WARNING: modules.load names not built: " + " ".join(absent))
EOF

# Kernel headers: the kernel's uapi plus the techpack uapi trees (later ones win:
# the xpeng/techpack copies are the ones the module steps build).
log "installing kernel headers"
kmake headers_install INSTALL_HDR_PATH="$KOUT/usr"
# Built in $TMP and swapped in at the end only if changed (see there).
H=$TMP/kernel-headers
cp -a "$KOUT/usr/include" "$H"
# bionic ships per-arch asm headers; a single-arch asm/ here would shadow them (as LineageOS' clean_headers did)
rm -rf "$H/asm" "$H/linux/swab.h"
UNIFDEF=$KOUT/scripts/unifdef
[ -x "$UNIFDEF" ] || die "no $UNIFDEF after headers_install"
install_uapi() {  # $1 = an include/uapi directory
    local src=$1 f out
    while IFS= read -r f; do
        out=$H/${f#"$src"/}
        mkdir -p "$(dirname "$out")"
        sed -E -e '
            s/([[:space:](])(__user|__force|__iomem)[[:space:]]/\1/g
            s/__attribute_const__([[:space:]]|$)/\1/g
            s@^#include <linux/compiler(|_types).h>@@
            s/(^|[^a-zA-Z0-9])__packed([^a-zA-Z0-9_]|$)/\1__attribute__((packed))\2/g
            s/(^|[[:space:](])(inline|asm|volatile)([[:space:](]|$)/\1__\2__\3/g
            s@#(ifndef|define|endif[[:space:]]*/[*])[[:space:]]*_UAPI@#\1 @
        ' "$f" > "$out.tmp"
        "$UNIFDEF" -U__KERNEL__ -D__EXPORTED_HEADERS__ "$out.tmp" > "$out" || [ $? -le 1 ]
        rm -f "$out.tmp"
    done < <(find "$src" -name '*.h' | sort)
}
for d in \
    qcom/opensource/audio-kernel qcom/opensource/camera-kernel qcom/opensource/display-drivers \
    qcom/opensource/dsp-kernel qcom/opensource/graphics-kernel qcom/opensource/mm-drivers/sync_fence \
    qcom/opensource/mm-sys-kernel/ubwcp qcom/opensource/securemsm-kernel \
    qcom/opensource/securemsm-kernel/smmu-proxy qcom/opensource/spu-kernel \
    qcom/opensource/synx-kernel qcom/opensource/video-driver \
    qcom/opensource/dataipa/drivers/platform/msm nxp/opensource/driver st/opensource/driver \
    xpeng/techpack/audio xpeng/techpack/camera xpeng/techpack/video; do
    install_uapi "$MODROOT/$d/include/uapi"
done
# The raw uapi asm-generic/signal.h defines struct sigaction, which bionic's <signal.h> also defines
# ("redefinition of 'sigaction'" in libdisplaydebug). bionic's cleaner renames the kernel's to
# __kernel_sigaction, as LineageOS' clean_headers.sh did.
ANDROID_BUILD_TOP=$TOP python3 "$TOP/bionic/libc/kernel/tools/clean_header.py" -u "$H/asm-generic/signal.h" >/dev/null \
    || die "clean_header.py failed on asm-generic/signal.h"

# Header libraries the HALs ask for by name (LineageOS defined these in hardware/qcom-caf/common).
cat > "$TMP/Android.bp" <<'EOF'
// Generated by device/motorola/xpeng/kernel/build-prebuilt.sh. Do not edit.
// Root namespace on purpose: the HALs that use these are not in a namespace.

cc_defaults {
    name: "xpeng_kernel_header_defaults",
    export_include_dirs: [
        "kernel-headers",
        "kernel-headers/audio",
    ],
    vendor_available: true,
    recovery_available: true,
}
EOF
for n in qti_kernel_headers audio_kernel_headers qti_audio_kernel_uapi qti_display_kernel_headers \
         qti_ipa_kernel_headers qti_video_kernel_uapi qti_gfx_kernel_uapi smmu_proxy_uapi_header; do
    printf '\ncc_library_headers {\n    name: "%s",\n    defaults: ["xpeng_kernel_header_defaults"],\n}\n' "$n" >> "$TMP/Android.bp"
done

# Rewriting these with the same bytes still changes their mtimes, and that alone makes
# Soong redo its whole analysis (hours on a 14 GB machine): replace them only if changed.
if [ -d "$DEST/kernel-headers" ] && diff -rq "$H" "$DEST/kernel-headers" >/dev/null; then
    log "kernel headers unchanged"
else
    rm -rf "$DEST/kernel-headers"
    cp -a "$H" "$DEST/kernel-headers"
fi
cmp -s "$TMP/Android.bp" "$DEST/Android.bp" || cp "$TMP/Android.bp" "$DEST/Android.bp"

log "done: $(cat "$KOUT/include/config/kernel.release") staged in $DEST"
