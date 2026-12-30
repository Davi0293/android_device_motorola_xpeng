#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

from extract_utils.extract import extract_fns_user_type
from extract_utils.extract_star import extract_star_firmware

from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)

from extract_utils.fixups_lib import (
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

# AOSPA: the QTI components device.mk enables provide the blobs commented out at the end of
# proprietary-files.txt; their vendor/qcom/common namespaces are imported for our blobs' dependencies.
namespace_imports = [
    'device/motorola/xpeng',
    'hardware/motorola',
    'hardware/qcom/wlan/qcwcn',
] + [f'vendor/qcom/common/{d}' for d in (
    'system/alarm', 'system/av', 'system/bt', 'system/display', 'system/gps', 'system/perf',
    'system/telephony', 'system/wfd', 'vendor/alarm', 'vendor/charging', 'vendor/display',
    'vendor/display/5.4', 'vendor/gps-legacy', 'vendor/perf', 'vendor/wlan-legacy',
)]


def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None


lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'com.qualcomm.qti.dpm.api@1.0',
        'libmmosal',
        'vendor.qti.diaghal@1.0',
        'vendor.qti.hardware.fm@1.0',
        'vendor.qti.hardware.wifidisplaysession@1.0',
        'vendor.qti.imsrtpservice@3.0',
        'motorola.hardware.camera.desktop@1.0',
        'motorola.hardware.camera.desktop@2.0',
    ): lib_fixup_vendor_suffix,
}

blob_fixups: blob_fixups_user_type = {
    'system_ext/etc/permissions/moto-telephony.xml': blob_fixup()
        .regex_replace('/system/', '/system_ext/'),
    'system_ext/priv-app/ims/ims.apk': blob_fixup()
        .apktool_patch('ims-patches'),
    # xpeng 6.6: the Adreno 863.1 drivers (blob-patches/xpeng_blob_patches.py: exact inputs only)
    'vendor/lib64/egl/libGLESv2_adreno.so': blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'gles863-fsr'),
    'vendor/lib64/hw/vulkan.adreno.so': blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'vk863-zclamp')
        .patch_file('blob-patches/xpeng_blob_patches.py', 'vk863-lrz-flush')
        .patch_file('blob-patches/xpeng_blob_patches.py', 'vk863-gs-pc-cntl6')
        .patch_file('blob-patches/xpeng_blob_patches.py', 'vk863-vtx-order'),
    (
        'vendor/lib/libadreno_utils.so',
        'vendor/lib64/libadreno_utils.so',
    ): blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'adreno-utils-align128'),
    # xpeng 6.6: C2D on its own 762.43 libgsl (libgsc.so): the 863.1 one breaks it (proprietary-files.txt)
    (
        'vendor/lib64/libC2D2.so',
        'vendor/lib64/libc2d30_bltlib.so',
    ): blob_fixup()
        .replace_needed('libgsl.so', 'libgsc.so'),
    # xpeng 6.6: the camera's OpenCL users on the 762.x/863.x OpenCL driver (NV12_512 image order renumbered)
    (
        'vendor/lib64/libarcsoft_distortion_correction.so',
        'vendor/lib64/libarcsoft_portrait_distortion_correction.so',
        'vendor/lib64/libdualcam_video_optical_zoom.so',
    ): blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'camera-cl-nv12-512'),
    # xpeng 6.6: clamp unsigned timestamp delta in Tundra 64-bit libqcodec2_v4l2codec.so (avoids UBSAN abort on EOS/seeks)
    'vendor/lib64/libqcodec2_v4l2codec.so': blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'qc2-v4l2-ts-underflow'),
    # xpeng 6.6: the codec service allocates too little memory for the store class of our libcodec2_hidl@1.0
    'vendor/bin/hw/vendor.qti.media.c2@1.0-service': blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'c2-store-size'),
    # xpeng 6.6: switch 64-bit WFD libwfdmmsrc_proprietary.so from audio@7.0 HAL capture to built-in TinyALSA AFE-PROXY TX
    'vendor/lib64/libwfdmmsrc_proprietary.so': blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'wfd-tinyalsa-capture'),
    # xpeng 6.6: adapt taro 64-bit WFD V4L2 encoder wrapper to lahaina techpack/video msm-vidc.ko UAPI
    'vendor/lib64/libwfdcodecv4l2_proprietary.so': blob_fixup()
        .patch_file('blob-patches/xpeng_blob_patches.py', 'wfd-lahaina-v4l2'),
    # xpeng 6.6: the post-boot script is executable on its own (QTI's 5.10 one, vendor/bin/init.kernel.post_boot.sh)
    'vendor/etc/init/hw/init.qti.kernel.rc': blob_fixup()
        .regex_replace(r'/vendor/bin/sh /vendor/bin/init\.kernel\.post_boot\.sh', '/vendor/bin/init.kernel.post_boot.sh'),
    # xpeng 6.6: the rmnet modules come from vendor_dlkm (vendor_modprobe.sh), not /vendor/lib/modules/5.4-gki;
    # Android 17 init rejects services without an explicit user (netmgrd drops privileges itself via ds_change_user_cap)
    'vendor/etc/init/netmgrd.rc': blob_fixup()
        .regex_replace(r'[^\n]*/vendor/lib/modules/5\.4-gki[^\n]*\n', '')
        .regex_replace(r'(service vendor\.netmgrd [^\n]+\n    class main)\n', r'\1\n    user root\n'),
    'vendor/lib64/libwvhidl.so': blob_fixup()
        .add_needed('libcrypto_shim.so'),
    'vendor/lib64/sensors.moto.so': blob_fixup()
        .add_needed('libbase_shim.so'),
    (
        'vendor/lib64/camera/components/com.mot.node.c2d.so',
        'vendor/lib64/camera/components/com.qti.node.dewarp.so',
        'vendor/lib64/camera/components/com.vidhance.node.ica.so',
        'vendor/lib64/camera/components/com.vidhance.node.processing.so'
    ): blob_fixup()
        .replace_needed('libui.so', 'libui-v34.so'),
}  # fmt: skip

extract_fns: extract_fns_user_type = {
    r'(bootloader|radio)\.img': extract_star_firmware,
}

module = ExtractUtilsModule(
    'xpeng',
    'motorola',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
    extract_fns=extract_fns,
    add_firmware_proprietary_file=True,
    add_generated_carriersettings=True,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
