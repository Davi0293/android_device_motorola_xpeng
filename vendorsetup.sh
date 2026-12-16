# Automatically check and apply required PixelOS source patches when setting up
# the build environment. Each patch is skipped if the fix is already present in
# the source tree. Set XPENG_SKIP_PATCHES=1 to disable.
_xpeng_top="$(gettop 2>/dev/null || pwd)"
if [ "${XPENG_SKIP_PATCHES:-0}" != "1" ]; then
    if [ -f "$_xpeng_top/device/motorola/xpeng/pixelos-patches/apply-patches.sh" ]; then
        bash "$_xpeng_top/device/motorola/xpeng/pixelos-patches/apply-patches.sh" "$_xpeng_top"
    fi
fi

# Automatically download and stage the XpengParts NPU bundle from the GitHub
# Release asset pinned in apps/parts/nn-bundle.sha256. A bundle previously
# staged from an older archive (its nn-bundle/.archive.sha256 stamp differs) is
# moved aside to nn-bundle.stale-<time> and replaced. A bundle without a stamp
# was provisioned by hand and is left alone. Set XPENG_SKIP_NPU=1 to disable.
if [ "${XPENG_SKIP_NPU:-0}" != "1" ]; then
    _xpeng_parts="$_xpeng_top/device/motorola/xpeng/apps/parts"
    if [ -f "$_xpeng_parts/stage-npu.py" ]; then
        _xpeng_want="$(cut -d' ' -f1 "$_xpeng_parts/nn-bundle.sha256" 2>/dev/null)"
        if [ -f "$_xpeng_parts/nn-bundle/.archive.sha256" ] && \
           [ "$(cat "$_xpeng_parts/nn-bundle/.archive.sha256")" != "$_xpeng_want" ]; then
            echo "[xpeng-npu] Staged NPU bundle is outdated; moving it aside"
            mv "$_xpeng_parts/nn-bundle" "$_xpeng_parts/nn-bundle.stale-$(date +%Y%m%d%H%M%S)"
        fi
        if [ ! -f "$_xpeng_parts/nn-bundle/product.mk" ]; then
            python3 "$_xpeng_parts/stage-npu.py" --download || \
                echo "[xpeng-npu] WARNING: NPU bundle download failed; XpengParts AI features will not build"
        fi
    fi
    unset _xpeng_parts _xpeng_want
fi
unset _xpeng_top
