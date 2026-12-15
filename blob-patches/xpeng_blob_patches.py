#
# SPDX-FileCopyrightText: The xpeng port
# SPDX-License-Identifier: Apache-2.0
#
# Binary fixes of vendor blobs, applied by extract-files.py (blob_fixup().patch_file('blob-patches/xpeng_blob_patches.py',
# '<fix>')). Each fix accepts only the exact input it was written for (sha256 + the original bytes at every site), so
# a new blob version fails loudly instead of being patched blindly. They are the xpeng 6.6 port's tools/glpatch scripts.
import struct
from hashlib import sha256

# ---- gles762-fsr: glGetFragmentShadingRatesEXT in the Adreno 762.43 GLES driver (arm64 libGLESv2_adreno.so)
# gles762-fsr.py: binary fix for glGetFragmentShadingRatesEXT in the Adreno 762.43 GLES driver (arm64
# libGLESv2_adreno.so, sha256 cc136470...). The driver's implementation is a stub: when the GPU has any
# shading-rate capability it writes *count = 0 and returns, so GL_EXT_fragment_shading_rate (hidden on the A660,
# esx_config can expose it) reports no rates although glShadingRateEXT works on the A660: measured fragment-shader
# invocations per pixel (tools/gpu8xx/glfixprobe) 1x2/2x1 1/2, 2x2 1/4, 4x2 and 4x4 1/8; 1x4, 4x1, 2x4 run at 1x1.
# The fix returns the rates the same driver's Vulkan side reports for the A660 (vkGetPhysicalDeviceFragmentShadingRatesKHR):
# 4x2 (1-2 samples), 2x2, 2x1 (up to 4 samples), 1x1 (all), largest first, with the EXT semantics: maxCount 0 ->
# count = number of rates; otherwise up to maxCount rates written and count = number written.
#
# Four sites (text vaddr == file offset in this library):
#   C1 0x2eb6b0, C2 0x308c10: the two copies of the stub (dispatch tables 3/5 and 4/6). Each has only 64 bytes, so
#      C1 holds part 1 and C2 jumps to C1, then holds part 2 and the rate table (C2+0x20).
#   W1 0x3cac1c, W2 0x3fe47c: the stub inlined in the two profiling-hook wrappers (tables 1/2); replaced by a call
#      to C1 with the wrapper's saved arguments (w1 = samples is still live there; x8 = 1 survives the call).
# Arguments of the implementation: x0 context, w1 samples, w2 maxCount, x3 count*, x4 rates*.
#   C1: cbz x3, RET; mov w9,#4; cmp w1,#2; b.le N; mov w9,#3; cmp w1,#4; b.le N; mov w9,#1
#       N: adr x10, TABLE_END; sub x10, x10, w9, uxtw #1; cmp w2,#1; b.lt STOREN; cmp w2,w9; csel w9,w2,w9,lt
#       mov w12,w9; b C2+4
#   C2: b C1; cbz x4, STOREN; LOOP: ldrh w11,[x10],#2; str w11,[x4],#4; subs w12,w12,#1; b.ne LOOP
#       STOREN: str w9,[x3]; RET: ret; .hword 0x96AC (4x2), 0x96A9 (2x2), 0x96A8 (2x1), 0x96A6 (1x1)
#   W1/W2: mov w2,w22; mov x3,x21; mov x4,x20; bl C1; nop x8
# Assembled with clang-r510928 (--target=aarch64-linux-android). The 32-bit library is not patched.
# Usage: gles762-fsr.py <in libGLESv2_adreno.so> <out>     (refuses any other input: sha256 + original bytes checked)
IN_SHA256 = 'cc136470436658166fce57f59efa526e176f82008c4f4adc609080b904602dd3'
STUB = ('090440f9285540f909696bb9c900003482000034640000b4430000b47f0000b9c0035fd60a6d6bb94affff3508716bb908ffff35'
        'fbffff170000000000000000')
INLINE = '2d0740f9a95540f92a696bb9aa0000352b6d6bb96b00003529716bb9a900003496000034740000b4550000b4bf0200b9'
NOP8 = '1f2003d5' * 8
SITES = [	# name, offset, original bytes, new bytes
	('C1', 0x2eb6b0, STUB, 'e3ab0eb4890080523f080071ad000054690080523f1000714d000054290080524aab0e104a4529cb5f0400716baa0e545f00096b'
			       '49b0891aec03092a4a750014'),
	('C2', 0x308c10, STUB, 'a88aff17a40000b44b2540788b4400b88c050071a1ffff54690000b9c0035fd6ac96a996a896a696' + '00' * 24),
	('W1', 0x3cac1c, INLINE, 'e203162ae30315aae40314aaa282fc97' + NOP8),
	('W2', 0x3fe47c, INLINE, 'e203162ae30315aae40314aa8ab4fb97' + NOP8),
]


def gles762_fsr(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h != IN_SHA256:
        raise ValueError(f'gles762-fsr: input sha256 {h} is not the 762.43 arm64 libGLESv2_adreno.so')
    for name, off, old, new in SITES:
        old, new = bytes.fromhex(old), bytes.fromhex(new)
        assert len(old) == len(new), name
        if b[off:off + len(old)] != old:
            raise ValueError(f'gles762-fsr: {name} at {off:#x}: original bytes differ')
        b[off:off + len(new)] = new


# ---- adreno-utils-align128: return 128-byte pixel alignment for YV12 chroma stride compatibility under Vulkan
KNOWN = {
    '73b7c435575d8aa88ccb9395133692bc62998c9582cc394d5867ff58c4437efb':
        ('arm64', 0xfc50, bytes.fromhex('58ecff17' + '00000000'), bytes.fromhex('00108052' + 'c0035fd6')),
    '1058d90315baf2c93dc39479f884aa95ee2fd0471c3160b07198addfd47583b3':
        ('thumb', 0xa8e4, bytes.fromhex('fbf738b9'), bytes.fromhex('8020' + '7047')),
}


def adreno_utils_align128(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h not in KNOWN:
        raise ValueError(f'adreno-utils-align128: unknown libadreno_utils.so (sha256 {h})')
    arch, off, old, new = KNOWN[h]
    if bytes(b[off:off + len(old)]) != old:
        raise ValueError(f'adreno-utils-align128: original bytes not found at {off:#x}')
    b[off:off + len(new)] = new


# ---- camera-cl-nv12-512: the camera's OpenCL users on the 762.x OpenCL driver
# camera-cl-nv12-512.py: lets xpeng's camera OpenCL users run on the Adreno 762.x OpenCL driver.
# ArcSoft distortion correction (0.6x ultrawide "UnDistort_CL"), portrait distortion correction and the dual-camera
# zoom transitions create their YUV images from a .rodata table {parent order, Y plane order, UV plane order} =
# {0x10C4, 0x413A, 0x413B}. 0x10C4 is the stock 530.54 driver's number for the NV12_512 parent; 762.x renumbered it
# to 0x4139 and rejects 0x10C4 (CL_INVALID_IMAGE_FORMAT_DESCRIPTOR -> green 0.6x preview). Measured with
# tools/clshim/clfmt (2026-11-25): both drivers accept the same parent orders except 0x10C4 (stock) / 0x4139 (762.43),
# both accept the 0x413A/0x413B plane views on them with the same geometry, and both decode identical bytes from the
# same dma-buf through them. (The 5.10 attempt mapped 0x10C4 to plain NV12 0x4133 and the planes to 0x4134/0x4135:
# a different layout, purple garbage.) The fix: 0x10C4 -> 0x4139 in the four tables; the plane orders stay.
# Usage: camera-cl-nv12-512.py <vendor root> <out dir>   writes <out dir>/lib64/<lib> for each patched library;
#        every input is checked (sha256 of the 5.10 release vendor.img's copy + the 3-word table at each site).
LIBS = {	# lib64 file: (sha256, [table offsets])
	'libarcsoft_distortion_correction.so': ('55db38a6c19396c2f528d76081b1ca495fcc7cb5546c74c3d7176ae1ba2785fc', [0x166288]),
	'libarcsoft_portrait_distortion_correction.so': ('347ddcdf7a58c0be2cbec39a1027be03e7e683fe28ffc2bc580a6d6de8dc2bec', [0x611518]),
	'libdualcam_video_optical_zoom.so': ('be2df58d8fd6c678c684b9a3f4febc5efc535a0b5f6f913eb98cca9ea0c55195', [0xc4330, 0xdb830]),
}
OLD = struct.pack('<III', 0x10C4, 0x413A, 0x413B)
NEW = struct.pack('<III', 0x4139, 0x413A, 0x413B)


def camera_cl_nv12_512(b: bytearray, name: str) -> None:
    sha, offs = LIBS[name]
    h = sha256(b).hexdigest()
    if h != sha:
        raise ValueError(f'camera-cl-nv12-512: {name}: sha256 {h}, expected {sha}')
    for o in offs:
        if b[o:o + 12] != OLD:
            raise ValueError(f'camera-cl-nv12-512: {name} at {o:#x}: not the {{0x10C4, 0x413A, 0x413B}} table')
        b[o:o + 12] = NEW


# ---- qc2-v4l2-ts-underflow: clamp unsigned timestamp delta in Tundra 64-bit libqcodec2_v4l2codec.so
# Tundra's arm64 libqcodec2_v4l2codec.so (AU_LINUX_ANDROID_LA.UM.9.14.R1.11.00.00.651.250.01) was built with
# -fsanitize=unsigned-integer-overflow. In QC2V4l2PollThread::prepareOutputsForDispatch(), two unsigned
# subtractions (timestamp - mLastTimestamp) abort media.hwcodec whenever an output buffer arrives with
# timestamp < mLastTimestamp (e.g., empty EOS buffers with ts=0, seeks, or B-frames).
# Replace both `b.lo __ubsan_handle_sub_overflow_minimal_abort` instructions with `csel xN, xzr, xN, lo`
# so negative deltas clamp to 0 (the existing `cbz` fallback then uses default 30fps / skips drop check).
QC2_V4L2_SHA256 = 'e1cde1f7b5920357970117d9451aee0f5c406ca95bcf9173d15aeda2accc5937'
QC2_V4L2_SITES = [
    ('ts_delta_fps', 0x14a698, struct.pack('<I', 0x54008ce3), struct.pack('<I', 0x9a8833e8)),   # csel x8, xzr, x8, lo
    ('ts_delta_drop', 0x14a76c, struct.pack('<I', 0x54008643), struct.pack('<I', 0x9a8933e9)),  # csel x9, xzr, x9, lo
]


def qc2_v4l2_ts_underflow(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h != QC2_V4L2_SHA256:
        raise ValueError(f'qc2-v4l2-ts-underflow: input sha256 {h} is not the Tundra arm64 libqcodec2_v4l2codec.so')
    for name, off, old, new in QC2_V4L2_SITES:
        if bytes(b[off:off + len(old)]) != old:
            raise ValueError(f'qc2-v4l2-ts-underflow: {name} at {off:#x}: original bytes differ')
        b[off:off + len(new)] = new


FIXES = {
    'gles762-fsr': lambda b, f: gles762_fsr(b),
    'adreno-utils-align128': lambda b, f: adreno_utils_align128(b),
    'camera-cl-nv12-512': lambda b, f: camera_cl_nv12_512(b, f.split('/')[-1]),
    'qc2-v4l2-ts-underflow': lambda b, f: qc2_v4l2_ts_underflow(b),
}


def blob_fixup(ctx, file, file_path, fix, *args, **kwargs):
    """extract_utils entry point: patch file_path in place."""
    with open(file_path, 'rb') as fp:
        b = bytearray(fp.read())
    FIXES[fix](b, file_path)
    with open(file_path, 'wb') as fp:
        fp.write(b)


if __name__ == '__main__':
    # manual use: xpeng_blob_patches.py <fix> <in> <out>
    import sys
    fix, i, o = sys.argv[1:4]
    with open(i, 'rb') as fp:
        b = bytearray(fp.read())
    FIXES[fix](b, i)
    with open(o, 'wb') as fp:
        fp.write(b)
    print(f'{o}: {fix}, sha256 {sha256(b).hexdigest()}')
