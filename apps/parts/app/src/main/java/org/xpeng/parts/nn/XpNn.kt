package org.xpeng.parts.nn

import java.io.File
import java.nio.ByteBuffer

/**
 * JNI to libxpnn (nn/xpnn.cpp): ONNX Runtime + the QNN HTP backend on the cDSP. Not thread safe: [NnProvider]
 * serialises the calls. The libraries live in this app's native library directory on system_ext (nn/build-nn.sh).
 */
internal object XpNn {
    /** dependency order; libQnnHtpV68Skel.so is the DSP side (a Hexagon ELF the DSP loader reads), never loaded here */
    private val LIBS = listOf(
        "libcdsprpc.so", "libQnnSystem.so", "libQnnHtpV68Stub.so", "libQnnHtp.so", "libonnxruntime.so", "libxpnn.so",
    )

    @Volatile
    private var loadedFrom: File? = null

    /**
     * Loads the libraries from [dir] by absolute path, in dependency order: what QNN later dlopens by name
     * (libQnnHtpV68Stub.so, libcdsprpc.so) is then already in this class loader's namespace.
     */
    @Synchronized
    fun load(dir: File) {
        if (loadedFrom != null) return
        for (lib in LIBS) System.load(File(dir, lib).path)
        loadedFrom = dir
    }

    /** a session (native pointer); throws RuntimeException with ONNX Runtime's / QNN's message */
    @JvmStatic external fun open(
        model: String, libDir: String, adspPath: String, perfMode: String,
        inScale: Float, inZp: Int, outScale: Float, outZp: Int,
    ): Long

    /** [input width, input height, output width, output height, output channels (1, or 3: image to image)] */
    @JvmStatic external fun shape(net: Long): IntArray

    /**
     * [rgba]: RGBA8888 [width] x [height], rows [stride] bytes apart (direct buffer); [out]: float32 output, row major
     * (direct buffer). Returns [preprocess us, run us, postprocess us, output min, output max]; throws on failure.
     */
    @JvmStatic external fun run(net: Long, rgba: ByteBuffer, width: Int, height: Int, stride: Int, out: ByteBuffer): FloatArray

    /**
     * An image-to-image model over a whole RGBA8888 image ([width] x [height], rows [stride] bytes apart) in tiles of
     * the model's size, [overlap] pixels shared between neighbours; [out]: RGBA8888, rows [outStride] bytes apart.
     * Returns [tiles, run us (the NPU), total us]; throws on failure.
     */
    @JvmStatic external fun tiles(
        net: Long, rgba: ByteBuffer, width: Int, height: Int, stride: Int, out: ByteBuffer, outStride: Int, overlap: Int,
    ): FloatArray

    /**
     * Video frame interpolation flow+mask model: two RGBA8888 frames ([rgba0], [rgba1]) of [width] x [height]
     * (rows [stride] bytes apart) -> 5 float32 planes (f0x, f0y, f1x, f1y, mask) of output width x height in [out].
     * Returns [pre us, run us, post us]; throws on failure.
     */
    @JvmStatic external fun vfi(
        net: Long, rgba0: ByteBuffer, rgba1: ByteBuffer, width: Int, height: Int, stride: Int, out: ByteBuffer,
    ): FloatArray

    @JvmStatic external fun close(net: Long)
}
