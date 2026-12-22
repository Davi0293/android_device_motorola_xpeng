# Moto G200 5G and Edge S30 (xpeng)

The `calcite` device tree targets AOSPA calcite (Android 17, `aospa_xpeng`, strict
64-bit only) on the Linux 6.6 lahaina GKI kernel. The PixelOS 17 tree stays on
the `seventeen` branch.

The kernel, device trees and external modules are built from
`kernel/motorola/xpeng{,-devicetrees,-modules}` by `kernel/build-prebuilt.sh`
into `device/motorola/xpeng-kernel`, which the board configuration consumes as
a prebuilt kernel. The kernel and first-stage modules go into the header-v3
boot and vendor_boot images, the remaining modules into the logical
`vendor_dlkm` partition, and `odm` carries board configuration. Legacy ION
allocators use `libion`'s DMA-BUF heap fallback
(`rom-patches/libion-dmabufheap-fallback.patch`) against `/dev/dma_heap/qcom,*`.

SELinux is permissive (`androidboot.selinux=permissive`) while the port settles.

## Source layout

The product lives in AOSPA's vendor tree: `vendor/aospa/products/xpeng/`
(`aospa_xpeng.mk` and `beans.xml`). `lunch aospa_xpeng-userdebug` syncs the
repositories `beans.xml` lists:

| Path | Repository | Branch |
| --- | --- | --- |
| `device/motorola/xpeng` | Davi0293/android_device_motorola_xpeng | `calcite` |
| `vendor/motorola/xpeng` | Davi0293/proprietary_vendor_motorola_xpeng | `calcite` |
| `kernel/motorola/xpeng` | Davi0293/android_kernel_motorola_xpeng | `seventeen` |
| `kernel/motorola/xpeng-devicetrees` | Davi0293/android_kernel_motorola_xpeng-devicetrees | `seventeen` |
| `kernel/motorola/xpeng-modules` | Davi0293/android_kernel_motorola_xpeng-modules | `seventeen` |
| `hardware/motorola` | Davi0293/android_hardware_motorola | `calcite` |

plus AOSPA's lahaina platform repositories (`products/platforms/lahaina.xml`): the
display, audio and media HALs built from source (`calcite-888`), the legacy GPS
HAL and the thermal HAL.

## Vendor blobs and QTI components

`device.mk` enables AOSPA's QTI common components (`TARGET_COMMON_QTI_COMPONENTS`,
blobs from `vendor/qcom/common`). Where a component and `vendor/motorola/xpeng`
ship the same blob, the component's copy is used: those entries are commented out
at the end of `proprietary-files.txt` and are not in the vendor repository. Kept from
our own vendor instead: the Adreno 863.1 stack (`adreno`), the codec2 v4l2 stack the
6.6 video driver needs (`media`), and `keymaster`/`qseecomd`, which must match the
device's TrustZone firmware. See the comment in `device.mk`.

## Build

```sh
source build/envsetup.sh
device/motorola/xpeng/kernel/build-prebuilt.sh   # after any kernel, module or DT change
lunch aospa_xpeng-userdebug
m otapackage   # or: vendor/aospa/build.sh xpeng (it runs lunch itself)
```

`kernel/build-prebuilt.sh` uses `prebuilts/clang/host/linux-x86/clang-r547379`, the
`gki_defconfig` + `vendor/*.config` fragments and the `xpeng/build/NN-*` module steps
that the PixelOS build used. It stages the Image, the base dtb, `dtbo.img`, the modules
(split by `modules.load.vendor_boot` + `modules.load.recovery` into `vendor_ramdisk/`,
the rest into `vendor_dlkm/`) and the uapi headers (kernel + techpacks) with the header
libraries the source-built HALs use (`qti_kernel_headers`, `audio_kernel_headers`, ...).
`CLEAN=1` rebuilds from scratch.

The Motorola sensors sub-HAL (double tap to wake), MotoActions (Android 17 Expressive
gestures UI), and MotoDolby (AOSPA Dolby Atmos UI) live directly in `hardware/motorola`
(`Davi0293/android_hardware_motorola`, branch `calcite`).

`vendorsetup.sh` applies the source patches in `rom-patches/` on
`source build/envsetup.sh`, skipping any that are already present. Set
`XPENG_SKIP_PATCHES=1` to opt out.

On a 16 GB RAM host, if Soong's Go garbage collector runs out of memory while
generating the Ninja graph (`rom-patches/soong-build-gogc.patch` passes the limits through):

```sh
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
