package org.xpeng.camera.camera

import android.graphics.Bitmap
import android.graphics.PointF
import android.graphics.RectF
import android.os.SharedMemory
import android.system.OsConstants
import org.xpeng.camera.nativelib.NativeLib
import java.io.File

/**
 * Portrait mode's blur for a processed picture: its relative depth from the NPU service ([NnService]),
 * then the background (and foreground) blur in native code (cpp/portrait.cpp). The subject is [focus] (a tap), else
 * the largest of [faces], else found in the depth map. Points and rectangles are normalized picture coordinates
 * (the bitmap as it is, before its EXIF rotation).
 */
object Portrait {
    /**
     * Blurs [bitmap] in place; [rotation]: degrees clockwise that turn it upright (its EXIF orientation), [blur]:
     * 0..1. Returns a log line; throws when there is no depth (the caller keeps the picture as it is). Call while
     * holding a [NnService.DEPTH] reference.
     */
    fun apply(
        bitmap: Bitmap,
        rotation: Int,
        blur: Float,
        focus: PointF?,
        faces: List<RectF>,
        tune: FloatArray? = null,
        dumpDir: File? = null,
    ): String {
        val s = NnService.sizes() ?: throw IllegalStateException("no depth service")
        SharedMemory.create("xpcam-portrait-rgba", s.inW * s.inH * 4).use { input ->
            SharedMemory.create("xpcam-portrait-depth", s.outW * s.outH * 4).use { output ->
                val inBuf = input.mapReadWrite()
                try {
                    check(NativeLib.portraitInput(bitmap, rotation, inBuf, s.inW, s.inH)) { "depth input failed" }
                } finally {
                    SharedMemory.unmap(inBuf)
                }
                // the service only reads it
                input.setProtect(OsConstants.PROT_READ)
                val r = NnService.depth(input, s.inW, s.inH, output)
                val outBuf = output.mapReadOnly()
                try {
                    dumpDir?.mkdirs()
                    val faceArray = FloatArray(faces.size * 4).also { a ->
                        faces.forEachIndexed { i, f ->
                            a[i * 4] = f.left
                            a[i * 4 + 1] = f.top
                            a[i * 4 + 2] = f.right
                            a[i * 4 + 3] = f.bottom
                        }
                    }
                    val log = NativeLib.portraitRender(
                        bitmap, outBuf, r.width, r.height, rotation, blur, focus?.x ?: -1f, focus?.y ?: -1f,
                        faceArray, tune, dumpDir?.path,
                    ) ?: throw IllegalStateException("blur failed")
                    return "$log; depth %.0f ms (NPU %.0f%s)".format(
                        r.totalMs, r.runMs, if (r.loadMs > 0) ", model load %.0f".format(r.loadMs) else "",
                    )
                } finally {
                    SharedMemory.unmap(outBuf)
                }
            }
        }
    }
}
