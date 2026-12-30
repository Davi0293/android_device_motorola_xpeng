#
# SPDX-FileCopyrightText: The xpeng port
# SPDX-License-Identifier: Apache-2.0
#
# Binary fixes of vendor blobs, applied by extract-files.py (blob_fixup().patch_file('blob-patches/xpeng_blob_patches.py',
# '<fix>')). Each fix accepts only the exact input it was written for (sha256 + the original bytes at every site), so
# a new blob version fails loudly instead of being patched blindly. They are the xpeng 6.6 port's tools/glpatch scripts.
import struct
from hashlib import sha256

# ---- gles863-fsr: glGetFragmentShadingRatesEXT in the Adreno 863.1 GLES driver (arm64 libGLESv2_adreno.so)
# The driver's implementation (+0x374a80, reached from every dispatch table, no inlined copies) checks the GPU's
# shading-rate capability words and then asks the hardware layer for the rate list; the A6xx layer answers with an
# empty list (mov w0, wzr; ret at +0x35ea00), so GL_EXT_fragment_shading_rate (hidden on the A660, esx_config
# exposes it) reports no rates although glShadingRateEXT works on the A660: measured fragment-shader invocations per
# pixel (tools/gpu8xx/glfixprobe) 1x2/2x1 1/2, 2x2 1/4, 4x2 and 4x4 1/8; 1x4, 4x1, 2x4 run at 1x1, the same as 762.43.
# The fix replaces the function with the rates the Vulkan side reports for the A660
# (vkGetPhysicalDeviceFragmentShadingRatesKHR): 4x2 (1-2 samples), 2x2, 2x1 (up to 4 samples), 1x1 (all), largest
# first, with the EXT semantics: maxCount 0 -> count = number of rates; otherwise up to maxCount rates written and
# count = number written. It is the 762.43 fix (gles762-fsr) in one piece, as the 863 function has room for it.
# Arguments: x0 context, w1 samples, w2 maxCount, x3 count*, x4 rates*.
#   cbz x3, RET; mov w9,#4; cmp w1,#2; b.le N; mov w9,#3; cmp w1,#4; b.le N; mov w9,#1
#   N: adr x10, TABLE_END; sub x10, x10, w9, uxtw #1; cmp w2,#1; b.lt STOREN; cmp w2,w9; csel w9,w2,w9,lt
#   cbz x4, STOREN; mov w12,w9; LOOP: ldrh w11,[x10],#2; str w11,[x4],#4; subs w12,w12,#1; b.ne LOOP
#   STOREN: str w9,[x3]; RET: ret; .hword 0x96AC (4x2), 0x96A9 (2x2), 0x96A8 (2x1), 0x96A6 (1x1)
# Assembled with clang-r596125 (--target=aarch64-linux-android). Text vaddr == file offset in this library.
# Measured on xpeng (2026-12-16): unpatched glGetFragmentShadingRatesEXT(1 sample) -> 0 rates; patched -> 4 rates
# 0x96ac 0x96a9 0x96a8 0x96a6, the same as patched 762.43, and the shading rates still take effect.
GLES863_SHA256 = '69ee8aca132cd34c28cbc9fb8b3626989150f688c55ff5a6fff417dedb4c61c6'
GLES863_SITE = 0x374a80
GLES863_OLD = ('fd7bbea9f30b00f9fd030091085440f989379052f30303aa0801098b090140b98901003402010034e40000b4090040f9e30304aa'
               '2aa542f940013fd6530000b4600200b9f30b40f9fd7bc2a8c0035fd60a0540b98afeff35080940b948feff35f9ffff17')
GLES863_NEW = ('a30200b4890080523f080071ad000054690080523f1000714d000054290080520a0200104a4529cb5f0400712b0100545f00096b'
               '49b0891ac40000b4ec03092a4b2540788b4400b88c050071a1ffff54690000b9c0035fd6ac96a996a896a696' + '00' * 4)


def gles863_fsr(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h != GLES863_SHA256:
        raise ValueError(f'gles863-fsr: input sha256 {h} is not the 863.1 arm64 libGLESv2_adreno.so')
    old, new = bytes.fromhex(GLES863_OLD), bytes.fromhex(GLES863_NEW)
    assert len(old) == len(new)
    if b[GLES863_SITE:GLES863_SITE + len(old)] != old:
        raise ValueError(f'gles863-fsr: original bytes differ at {GLES863_SITE:#x}')
    b[GLES863_SITE:GLES863_SITE + len(new)] = new


# ---- adreno-utils-align128: return 128-byte pixel alignment for YV12 chroma stride compatibility under Vulkan
# get_gpu_pixel_alignment -> mov w0, #128; ret. 863.1 arm64 (0x15f00) and 762.43 arm64/thumb.
KNOWN = {
    '0de233a57bda2f647ba929cbdec577d4172df7dc00e674709e38a87c085b3b85':
        ('arm64', 0x15f00, bytes.fromhex('5ce2ff17' + '00000000'), bytes.fromhex('00108052' + 'c0035fd6')),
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
# 863.1 (2026-12-16, clfmt): same answers as 762.43 (0x10C4 rejected, 0x4139 + 0x413A/0x413B views accepted, same
# geometry) and the same decoded bytes from the same dma-buf, so the fix holds on 863.1 unchanged.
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


# ---- vk863-zclamp: VK_EXT_depth_range_unrestricted in the Adreno 863.1 Vulkan driver (arm64 vulkan.adreno.so)
# When the driver packs the viewport (+0x292920..), it clamps each viewport's min/max depth to [0, 1]
# (fminnm v31.2s, v26.2s, v6.2s; fmax v20.2s, v31.2s, v7.2s with v6 = 1.0, v7 = 0.0) before storing the
# GRAS_CL_VIEWPORT_ZCLAMP range at [x14 + 0x80]. That range is what depth clamping clamps to on the A6xx (Turnip: zclamp
# = min/max of the viewport depths, the clamp itself = depthClampEnable). The fix leaves out the first of the two
# (mov v31.8b, v26.8b), so a clamping pipeline clamps to the viewport range up to its own upper end as the spec asks
# (it is [0, 1] for every viewport inside [0, 1], so nothing changes for them). The lower end stays at 0: with one below
# it the A660 stores that lower end for every depth (2026-12-24, xpvk-test probe zraw), so a range such as [-1, 2] lost
# its whole picture when the second instruction was left out too. The wrapper (xpvk/dru.c) relies on it:
# its depth-range variants write gl_FragCoord.z (not clamped by the hardware) as fragment depth with clamping on.
# Measured on xpeng (2026-12-17, vkexttest depth_range_unrestricted, D32_SFLOAT, viewport [0, 2]): unpatched, depth
# written by the fragment shader is clamped to 1.0 with depth clamp on; patched, 1.5 for NDC z 0.75, 0.5 for 0.25,
# and z 1.2 still clipped; a [0, 1] viewport gives the same results as unpatched.
VK863_SHA256 = '6198ae003ba124fcfef223a94b6b81fa593638c655e342e9d18fd1897f70aae9'
VK863_ZCLAMP_SHA256 = '352efdcc0829beb5ad45e1ba6a162e9eaa5071136bd703f8b354e7d10966e751'
VK863_SITES = ((0x292938, '5fc7a60e', '5f1fba0e'),)


def vk863_zclamp(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h != VK863_SHA256:
        raise ValueError(f'vk863-zclamp: input sha256 {h} is not the 863.1 arm64 vulkan.adreno.so')
    for off, old, new in VK863_SITES:
        if b[off:off + 4] != bytes.fromhex(old):
            raise ValueError(f'vk863-zclamp: original bytes differ at {off:#x}')
    for off, old, new in VK863_SITES:
        b[off:off + 4] = bytes.fromhex(new)


# ---- vk863-lrz-flush: flush/invalidate on-chip LRZ cache after read-only LRZ passes in Adreno 863.1 (vulkan.adreno.so)
# On A650/A660 (gen3+ GPU direction tracking + LRZ fast-clear), CP_EVENT_WRITE(LRZ_FLUSH) both flushes dirty fast-clear
# cache lines and invalidates the on-chip FC/direction/view cache. In ValidateLrzState (+0x281cf8..+0x281d34), the
# per-pass LRZ flags word [rp+0x60] tracks bit 3 (0x08: any draw had GRAS_LRZ_CNTL.ENABLE=1, ORed across secondaries at
# +0x2d6ba8) and bit 6 (0x40: any draw had GRAS_LRZ_CNTL.DIR_WRITE=1, i.e. depth write). All four end-of-pass LRZ_FLUSH
# emitters (direct +0x27b558, GMEM +0x294634, bin-dir +0x295330, vis +0x29d6bc) only test bit 6 (tbz wR, #6), skipping
# LRZ_FLUSH at the end of read-only depth passes (Z_WRITE=0, LRZ_ENABLE=1). When a read-only pass on depth buffer A is
# followed in the same submit by a pass on a different depth buffer B whose LRZ was invalidated via GRAS_LRZ_VIEW_INFO=
# 0xffffffff (e.g. Super Mario Odyssey Cascade Kingdom half-res 720x405 mist after depth downsample), the A660 reuses
# buffer A's stale on-chip cache (view=0, dir=LESS, fc1=1) instead of reloading buffer B's 0xffffffff view from RAM,
# culling ~99% of buffer B's fragments against B's stale/zeroed Z16 LRZ buffer. Changing the four guards from bit 6 to
# bit 3 (tbz wR, #6 -> #3) matches Turnip's tu_lrz_tiling_end() policy while preserving both HW LRZ fast-clear and full
# cross-pass LRZ culling (lrz_probe4/5: 3600/291600 -> 291600/291600; lrz_probe2 300-quad cross-pass: 3.45 ms vs 3.35 ms
# stock and 15.10 ms without cross-pass LRZ; bench3d 32-pass GPU: 6.463 ms vs 6.475 ms stock).
VK863_LRZ_FLUSH_SHA256 = 'c53b399417281c5e1f3df97911ac3f8b087084e66193ca9ce00bfa2aa1eb4379'
VK863_LRZ_FLUSH_SITES = (
    ('direct_end',  0x27b558, '280c3036', '280c1836'),  # tbz w8,  #6 -> #3
    ('gmem_end',    0x294634, '590c3036', '590c1836'),  # tbz w25, #6 -> #3
    ('bindir_end',  0x295330, '7c0c3036', '7c0c1836'),  # tbz w28, #6 -> #3
    ('vis_end',     0x29d6bc, '370c3036', '370c1836'),  # tbz w23, #6 -> #3
)


def vk863_lrz_flush(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h not in (VK863_SHA256, VK863_ZCLAMP_SHA256):
        raise ValueError(f'vk863-lrz-flush: input sha256 {h} is not the 863.1 arm64 vulkan.adreno.so')
    for name, off, old, new in VK863_LRZ_FLUSH_SITES:
        if bytes(b[off:off + 4]) != bytes.fromhex(old):
            raise ValueError(f'vk863-lrz-flush: {name} at {off:#x}: original bytes differ')
    for name, off, old, new in VK863_LRZ_FLUSH_SITES:
        b[off:off + 4] = bytes.fromhex(new)


# ---- vk863-gs-pc-cntl6: emit PC_PRIMITIVE_CNTL_6 (0x9b06) in Adreno 863.1 GS pipelines (vulkan.adreno.so)
# On A6XX (Adreno 660), PC_PRIMITIVE_CNTL_6.STRIDE_IN_VPC (0x9b06, bits [10:0]) tells the Primitive Collector the
# per-primitive GS Local Memory stride in 16-byte vec4s so it caps primitives/wave to fit the 16 KB SP LM budget
# (Mesa a6xx.xml / Turnip tu_pipeline.cc). Qualcomm's A6x driver computes STRIDE_IN_VPC = (primSizeBytes + 15) >> 4
# into both A6xGraphicsPipeline+0x524 (+0x2ba1d4..+0x2ba22c) and A6xGraphicsPipelineLibrary+0x55c (+0x32c1f4..+0x32c22c),
# right after PC_GS_PARAM_0 (0x9b05) at +0x520 / +0x558, but both WriteGsRegs emitters (+0x2c6c1c and +0x32cc78) emit
# 0x9b05 with count=1 (0x409b0501) and never emit 0x9b06 anywhere in the binary. With 0x9b06=0, PC always packs the max
# floor(64/vertices_in)=21 triangles/wave; whenever 21*primSize > 16384 B (primSize > 780 B, e.g. Azahar's 7-vec4 + pos
# + clip[2] VS->GS shader at 840 B/tri under 863.1's 32 B/slot linker stride, or any >=14-vec4 GS even on 819.0), LM
# wraps/overflows across primitives in the wave, causing stretched geometry explosions and varying corruption.
# Zero-size-delta in-place fix at both sites: merge consecutive SP_GS_CNTL_0 (0xa870) + SP_GS_CNTL_1 (0xa871) into one
# count=2 Type4 packet (0x48a87002, saving 1 dword) and expand PC_GS_PARAM_0 (0x9b05) to count=2 (0x409b0502, using that
# dword to also write +0x524 / +0x55c as 0x9b06). Exact instruction fit (23 and 27 insns, all 8-byte aligned stp), same
# IB length (+0x38 / +0x30) and preserved callee-saved regs. Verified on A660: Azahar br_ubo (bare & xpvk barycentric)
# and edge/v7..v28 + vsparse go from 20/20 FAIL to 0/20 FAIL (border=0 inside=0), emitting reg 9b06 = 0x35 on br_ubo.
VK863_GS_PC_CNTL6_SITES = (
    ('gfx_pipe_gs', 0x2c6c1c,
     '25008e5231208e520515a9721115a872f50100b922a09252f54100fc0215a872f90d00b927609252981245b90715a872'
     '21a080526113a872e56102298b1645b9f12d0329831a45b9e20d0429881e45b9e7210529862245b9e1190629',
     '45008e520515a972f50100b9f54100fcf90d00b9981245b98b1645b9e561022922a092520215a872eb090329831a45b9'
     '276092520715a872e31d0429881e45b941a080526113a872e8050529862245b9912645b9e64506291f2003d5'),
    ('gpl_pipe_gs', 0x32cc78,
     '603645b9228091520215a97224008e520415a97226208e520615a8722aa09252020100290a15a872634245b92b609252'
     '0b15a87229a080526913a87201c10091e00313aa62008052040d0129654645b906150229674e45b90a1d0329755245b9'
     '0b5504296c5a45b909310529',
     '603645b9228091520215a9720201002944008e520415a972634245b9654645b9040d01292aa092520a15a87205290229'
     '674e45b92b6092520b15a872072d0329755245b949a080526913a872152504296c5a45b96d5e45b90c35052901c10091'
     'e00313aa620080521f2003d5'),
)


def vk863_gs_pc_cntl6(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h not in (VK863_SHA256, VK863_ZCLAMP_SHA256, VK863_LRZ_FLUSH_SHA256):
        raise ValueError(f'vk863-gs-pc-cntl6: input sha256 {h} is not the 863.1 arm64 vulkan.adreno.so')
    for name, off, old_hex, new_hex in VK863_GS_PC_CNTL6_SITES:
        old, new = bytes.fromhex(old_hex), bytes.fromhex(new_hex)
        assert len(old) == len(new), name
        if bytes(b[off:off + len(old)]) != old:
            raise ValueError(f'vk863-gs-pc-cntl6: {name} at {off:#x}: original bytes differ')
    for name, off, old_hex, new_hex in VK863_GS_PC_CNTL6_SITES:
        new = bytes.fromhex(new_hex)
        b[off:off + len(new)] = new


# ---- vk863-vtx-order: rebuild the vertex attribute list for a new shader in Adreno 863.1 (vulkan.adreno.so)
# With VK_DYNAMIC_STATE_VERTEX_INPUT_EXT the driver keeps VFD_DECODE (0xa090..) in a per-command-buffer copy (+0xe10), in
# the order in which the bound vertex shader lists its inputs; VFD_DEST_CNTL (0xa0d0..) comes from the pipeline in the same
# order. ValidateDraw (+0x28450c) builds that copy again only when dirty bit 12 is set (vkCmdSetVertexInputEXT with other
# contents), not when another pipeline was bound (bit 3, +0x2efde8). Two shaders with the same vertex input state but
# another input order, or reading other parts of it, then get each other's attributes. The shader object path in the same
# driver (+0x2ebd14) tests both: bit 12 and its own "shader changed" bit 51.
# Seen in Super Mario Odyssey (Cascade Kingdom, two-Chain-Chomp arena): grass lists its inputs 0,2,1,3,4 and the sand pit
# drawn next 0,1,2,3,4, so the pit took its normal (0, 1, 0) for its colour and turned neon green.
# The count is already in [sp, #0x98] (+0x284360), so its two loads make room for the second test:
#   tbnz w17, #12, +8; tbz w17, #3, 0x28493c (keep the list); ldr w5, [sp, #0x98]
# Verified on A660: tools vtxorder (one vertex input state, 576 shader pairs) 290 wrong -> 0.
VK863_GS_PC_CNTL6_SHA256 = '35752438a70ee0cf33eeeb6c6cca31e7ac23b354ed58077fa36c7b0565e38a5b'
VK863_VTX_ORDER_SITES = (
    ('validate_draw', 0x28450c, '91216036d84640f905f341b9', '5100603771211836e59b40b9'),
)


def vk863_vtx_order(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h not in (VK863_SHA256, VK863_ZCLAMP_SHA256, VK863_LRZ_FLUSH_SHA256, VK863_GS_PC_CNTL6_SHA256):
        raise ValueError(f'vk863-vtx-order: input sha256 {h} is not the 863.1 arm64 vulkan.adreno.so')
    for name, off, old_hex, new_hex in VK863_VTX_ORDER_SITES:
        old, new = bytes.fromhex(old_hex), bytes.fromhex(new_hex)
        assert len(old) == len(new), name
        if bytes(b[off:off + len(old)]) != old:
            raise ValueError(f'vk863-vtx-order: {name} at {off:#x}: original bytes differ')
    for name, off, old_hex, new_hex in VK863_VTX_ORDER_SITES:
        new = bytes.fromhex(new_hex)
        b[off:off + len(new)] = new


# ---- c2-store-size: heap overflow in the 64-bit codec service (vendor.qti.media.c2@1.0-service)
# main() allocates utils::ComponentStore itself, with the size it had when the blob was built (0x108). The class lives in
# our source-built libcodec2_hidl@1.0.so and has grown since (mMultiAccessUnitReflector): its constructor puts RefBase at
# +0x110, so the object needs 0x120 bytes and RefBase::mRefs lies in the next heap block. When that block is reused,
# mRefs reads as 0 and the service dies in RefBase::decStrong (from _hidl_createInterface / _hidl_listComponents),
# usually while a client builds its codec list after boot.
# The fix: mov w0, #0x108 -> mov w0, #0x120 right before operator new. Too big is harmless if the class shrinks; check
# the size again if it grows. Seen on xpeng (2026-12-24, RedMagic port with the same two files): crash on 3 of 3 boots
# before, 0 of 3 after. Text vaddr == file offset here.
C2_SERVICE_SHA256 = 'a9c3d887e5a9da1aa992ebd38f902ab958656aa51ac39ce087acbee3523b2b3a'
C2_SERVICE_SITE = 0x2314
C2_SERVICE_OLD = bytes.fromhex('00218052')
C2_SERVICE_NEW = bytes.fromhex('00248052')


def c2_store_size(b: bytearray) -> None:
    h = sha256(b).hexdigest()
    if h != C2_SERVICE_SHA256:
        raise ValueError(f'c2-store-size: input sha256 {h} is not the known vendor.qti.media.c2@1.0-service')
    if bytes(b[C2_SERVICE_SITE:C2_SERVICE_SITE + 4]) != C2_SERVICE_OLD:
        raise ValueError(f'c2-store-size: original bytes differ at {C2_SERVICE_SITE:#x}')
    b[C2_SERVICE_SITE:C2_SERVICE_SITE + 4] = C2_SERVICE_NEW


FIXES = {
    'gles863-fsr': lambda b, f: gles863_fsr(b),
    'vk863-zclamp': lambda b, f: vk863_zclamp(b),
    'vk863-lrz-flush': lambda b, f: vk863_lrz_flush(b),
    'vk863-gs-pc-cntl6': lambda b, f: vk863_gs_pc_cntl6(b),
    'vk863-vtx-order': lambda b, f: vk863_vtx_order(b),
    'adreno-utils-align128': lambda b, f: adreno_utils_align128(b),
    'camera-cl-nv12-512': lambda b, f: camera_cl_nv12_512(b, f.split('/')[-1]),
    'qc2-v4l2-ts-underflow': lambda b, f: qc2_v4l2_ts_underflow(b),
    'c2-store-size': lambda b, f: c2_store_size(b),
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
