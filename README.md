# Moto G200 5G and Edge S30 (xpeng)

The `seventeen` device tree targets PixelOS 17 (`custom_xpeng`, strict 64-bit
only). It builds the Linux 6.6 lahaina kernel, device trees, and external
modules from source. The kernel and first-stage modules go into the header-v3
boot and vendor_boot images. The remaining modules go into the logical
`vendor_dlkm` partition, and `odm` carries board configuration. Legacy ION
allocators use `libion`'s DMA-BUF heap fallback (`pixelos-patches/libion-dmabufheap-fallback.patch`)
against `/dev/dma_heap/qcom,*` instead of an out-of-tree kernel module.

## Source layout

Place this repository at `device/motorola/xpeng` in a PixelOS `seventeen`
checkout. `custom.dependencies` lists the additional repositories and their
checkout paths:

| Path | Branch |
| --- | --- |
| `device/motorola/xpeng` | `seventeen` |
| `vendor/motorola/xpeng` | `seventeen` |
| `kernel/motorola/xpeng` | `seventeen` |
| `kernel/motorola/xpeng-devicetrees` | `seventeen` |
| `kernel/motorola/xpeng-modules` | `seventeen` |
| `hardware/motorola` | `lineage-24.0` |

The vendor repository starts with the upstream xpeng and SM7325-common
proprietary files needed by the standalone product. Its port commit applies
the changed blobs and scripts. The five replacement FastRPC files are
installed directly under `/vendor/lib64`. For re-extraction, use a source
containing the 6.6 replacements listed in `proprietary-files.txt`. The
extractor includes fixups for matching unpatched GPU and camera blobs.

Install Git LFS and fetch the radio firmware before running the build.
Kati checks the SHA-1 of each firmware image during Makefile evaluation.

```sh
git -C vendor/motorola/xpeng lfs pull
```

The PixelOS revision used here needs a small set of source patches under
`pixelos-patches/`. `vendorsetup.sh` runs `pixelos-patches/apply-patches.sh`
automatically on `source build/envsetup.sh`: for every patch it checks whether
the fix is already present in the source tree (fixed upstream or previously
applied) and skips it if so. Set `XPENG_SKIP_PATCHES=1` to opt out, or run
`device/motorola/xpeng/pixelos-patches/apply-patches.sh` manually.

Individual patches (if applying by hand from the PixelOS top):

```sh
git -C external/google-highway apply ../../device/motorola/xpeng/pixelos-patches/google-highway-vendor-variant.patch
git -C external/skia apply ../../device/motorola/xpeng/pixelos-patches/skia-vendor-variant.patch
git -C external/XMP-Toolkit-SDK apply ../../device/motorola/xpeng/pixelos-patches/xmp-toolkit-vendor-variant.patch
```

Use the default `out` directory or an absolute `OUT_DIR` with the
original LineageOS kernel rules. For a custom relative `OUT_DIR`, apply
the following patch to resolve the output and host tools from the ROM
checkout before Kbuild changes directories.

```sh
git -C vendor/lineage apply ../../device/motorola/xpeng/pixelos-patches/lineage-relative-kernel-out.patch
```

Apply the recovery and vold include fixes if `PublicVolume.cpp` lacks
`<algorithm>` or `VolumeManager.h` lacks `<vector>`.

```sh
git -C bootable/recovery apply ../../device/motorola/xpeng/pixelos-patches/recovery-volume-headers.patch
git -C system/vold apply ../../device/motorola/xpeng/pixelos-patches/system-vold-algorithm-header.patch
```

Apply the QCOM HAL Clang 22 / C++23 compatibility fixes for lahaina vendor
components:

```sh
git -C vendor/qcom/opensource/vibrator apply ../../../../device/motorola/xpeng/pixelos-patches/qcom-vibrator-memory-header.patch
git -C vendor/qcom/opensource/display apply ../../../../device/motorola/xpeng/pixelos-patches/qcom-display-config-mutex-header.patch
git -C vendor/qcom/opensource/data-ipa-cfg-mgr-legacy-um apply ../../../../device/motorola/xpeng/pixelos-patches/qcom-ipacm-vector-header.patch
git -C vendor/qcom/opensource/audio-hal/st-hal apply ../../../../../device/motorola/xpeng/pixelos-patches/qcom-st-hal-extern-dbg-trace.patch
git -C hardware/qcom-caf/wlan apply ../../../device/motorola/xpeng/pixelos-patches/qcom-wlan-qcwcn-forward-decls.patch
```

Apply the `libion` DMA-BUF heap fallback patch and the Codec2 DMA-BUF usage
fallback patch so legacy vendor libraries and Lahaina Codec2 allocate via
`/dev/dma_heap/qcom,*` on Linux 6.6:

```sh
git -C system/memory/libion apply ../../../device/motorola/xpeng/pixelos-patches/libion-dmabufheap-fallback.patch
git -C frameworks/av apply ../../device/motorola/xpeng/pixelos-patches/codec2-dmabuf-usage-fallback.patch
```

Apply the Lineage generator fix if it uses `RuleBuilder.Sbox` for the
kernel header action. The header library needs the complete generated
include tree (with arch-specific `usr/include/asm` and `linux/swab.h` pruned
so 32-bit ARM uses Bionic's headers), and the action tracks the kernel and
Bionic scripts it runs.

```sh
git -C vendor/lineage apply ../../device/motorola/xpeng/pixelos-patches/lineage-kernel-header-generation.patch
```

Run the graph check from the PixelOS top:

```sh
source build/envsetup.sh
lunch custom_xpeng-trunk_staging-userdebug
m nothing
```

For a local checkout that uses symlinks into the port workspace, export
`ALLOW_BP_UNDER_SYMLINKS=true` before lunch so Soong indexes their Android.bp
files. The `m nothing` target checks build graph generation.

For a host-side test of the kernel images, ODM image, and app targets, run:

```sh
m bootimage dtboimage vendorbootimage vendor_dlkmimage odmimage XpengCamera XpengParts
```

To build the full flashable PixelOS OTA package and partition images:

```sh
m pixelos
```

If this PixelOS revision crashes in Go's garbage collector while generating
the Ninja graph on a 16 GB RAM host, set `SOONG_INCREMENTAL_ANALYSIS=false`
and optionally apply `soong-build-gogc.patch` to pass tuned Go GC limits
through `bootstrap.ninja`:

```sh
git -C build/soong apply ../../device/motorola/xpeng/pixelos-patches/soong-build-gogc.patch
export SOONG_INCREMENTAL_ANALYSIS=false
export SOONG_BUILD_GOGC="25 GOMEMLIMIT=11GiB GOMAXPROCS=4"
```

## Camera and Parts

Soong builds XpengCamera and XpengParts from the sources under `apps/`.
Both install as privileged apps in `system_ext`. Parts uses the ROM's
platform certificate for its SELinux mapping and includes the
PACKAGE_USAGE_STATS allowlist. The camera allowlist in `vendor.prop`
enables the full-resolution camera client.

The source snapshots are Camera `93b2d93` and Parts `9322a07` from the
standalone app repositories. The device copies have their own Soong
metadata and participate in ROM signing.

To build just the app targets after lunch, run:

```sh
m XpengCamera XpengParts
```

This runs the Soong-generated build rules for the apps and their native dependencies.

### Local NPU provisioning

Portrait depth and AI denoise require the NPU bundle. `vendorsetup.sh`
automatically downloads, SHA-256 verifies (against `apps/parts/nn-bundle.sha256`),
and stages the pinned `xpeng-parts-npu-bundle.tar.zst` GitHub Release asset into
`apps/parts/nn-bundle/` on `source build/envsetup.sh` if it is not already present.
Set `XPENG_SKIP_NPU=1` to opt out, or stage it manually:

```sh
python3 device/motorola/xpeng/apps/parts/stage-npu.py --download
# or from a local archive / custom HTTPS URL:
python3 device/motorola/xpeng/apps/parts/stage-npu.py \
    --archive /path/to/xpeng-parts-npu-bundle.tar.zst
```

To prepare the inputs locally, use the standalone Parts repository's
`nn/build-nn.sh`. It uses ONNX Runtime Android QNN 1.29.0, QNN 2.42.0,
the FastRPC userspace library, and the two V68 model contexts. The
ROM build compiles the Parts JNI wrapper from source.

```sh
python3 device/motorola/xpeng/apps/parts/stage-npu.py \
    /path/to/parts-nn \
    /path/to/onnxruntime-android-qnn-aar/headers
```

The staging script checks the runtime and model hashes and writes the
local `apps/parts/nn-bundle` build inputs. Keep that directory with the
device tree when moving a prepared checkout to another build host.
