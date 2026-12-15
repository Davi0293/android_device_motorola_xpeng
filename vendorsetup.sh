# Automatically check and apply required PixelOS source patches when setting up
# the build environment. Each patch is skipped if the fix is already present in
# the source tree. Set XPENG_SKIP_PATCHES=1 to disable.
if [ "${XPENG_SKIP_PATCHES:-0}" != "1" ]; then
    _xpeng_top="$(gettop 2>/dev/null || pwd)"
    if [ -f "$_xpeng_top/device/motorola/xpeng/pixelos-patches/apply-patches.sh" ]; then
        bash "$_xpeng_top/device/motorola/xpeng/pixelos-patches/apply-patches.sh" "$_xpeng_top"
    fi
    unset _xpeng_top
fi
