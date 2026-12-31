package com.xpeng.camera;

import android.graphics.Bitmap;
import android.graphics.Matrix;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.util.Size;
import cn.nubia.camera.devicecontroller.ByteArrayPictureCallback;
import cn.nubia.camera.devicecontroller.ByteArrayProxy;
import cn.nubia.camera.devicecontroller.IPictureCallback;
import cn.nubia.camera.devicecontroller.IShutterCallback;
import cn.nubia.camera.devicecontroller.MetadataCallback;
import cn.nubia.camera.nightscene.NightSceneStreamController;
import cn.nubia.camera.pro.DngTake;
import cn.nubia.cameraframework.CameraDeviceProxy;
import cn.nubia.cameraframework.ImageReaderProxy;
import cn.nubia.cameraframework.async.ImageProxy;
import java.io.ByteArrayOutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import org.xpeng.camera.nativelib.NativeLib;

/**
 * Night mode. On a RedMagic the camera driver merges the frames; without that the app took no picture at all.
 * Here the app takes its normal picture, a burst of full-size frames follows the same request, and our camera's merge makes one
 * picture of them. It goes back to the app in place of the first one, with that one's photo information (EXIF). Whenever
 * something is missing, the app gets the first one.
 */
public final class Night implements ByteArrayPictureCallback {
    private static final int YUV = 35, FRAMES = 12, BUFFERS = 6, TOO_FEW = 3, WAIT_MS = 9000;
    private static final Handler FRAMES_IN, MERGE;
    static {
        HandlerThread in = new HandlerThread("night-frames"), merge = new HandlerThread("night-merge");
        in.start();
        merge.start();
        FRAMES_IN = new Handler(in.getLooper());
        MERGE = new Handler(merge.getLooper());
    }

    private static ImageReaderProxy reader;     // of the current session, or null
    private static Size size;
    private static volatile Night waiting;      // for the app to send its request
    private static volatile Night taking;

    private final IPictureCallback app;
    private final long start = SystemClock.elapsedRealtime();
    private long burst;
    private int expected = FRAMES, got, orientation;
    private String light = "";
    private byte[] first;
    private long firstTime;
    private CameraDeviceProxy device;
    private Handler caller;
    private boolean done;

    private Night(IPictureCallback app) {
        this.app = app;
    }

    /** The Night session is being put together: our stream joins the app's. */
    public static void stream(CameraDeviceProxy camera, ArrayList<Object> streams, Size picture) {
        reader = null;
        try {
            CameraCharacteristics c = camera.getCameraCharacteristics();
            StreamConfigurationMap map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            Integer facing = c.get(CameraCharacteristics.LENS_FACING);
            if (facing == null || facing != CameraMetadata.LENS_FACING_BACK || map == null || !Arrays.asList(map.getOutputSizes(YUV)).contains(picture)) {
                return;
            }
            ImageReaderProxy r = new ImageReaderProxy(picture.getWidth(), picture.getHeight(), YUV, BUFFERS);
            r.setOnImageAvailableListener(in -> {
                ImageProxy image = in.acquireNextImage();
                if (image != null) {
                    Night n = taking;
                    if (n != null) {
                        n.frame(image);
                    }
                    image.close();
                }
            }, FRAMES_IN);
            streams.add(r);
            size = picture;
            reader = r;
        } catch (RuntimeException e) {
            Log.e(Lenses.TAG, "night: no frames", e);
        }
    }

    /** The shutter, in place of RedMagic's night engine */
    public static boolean take(NightSceneStreamController camera, IShutterCallback shutter, IPictureCallback picture, MetadataCallback data) {
        if (reader == null || !(picture instanceof ByteArrayPictureCallback)) {
            return camera.takePicture(shutter, picture, data);
        }
        Night n = new Night(picture);
        waiting = n;
        boolean ok = camera.takePicture(shutter, n, data);
        if (!ok) {
            waiting = null;
        }
        return ok;
    }

    /** The shutter with RAW on: the app's raw file, and our merge for the photo next to it */
    public static void take(DngTake raw, IPictureCallback picture, MetadataCallback data) {
        if (reader == null || !(picture instanceof ByteArrayPictureCallback)) {
            raw.take(picture, data);
            return;
        }
        Night n = new Night(picture);
        waiting = n;
        raw.take(n, data);
    }

    /** The app has sent a request of its own: ours follow it. */
    public static void sent(CameraCaptureSession session, CaptureRequest request) {
        Night n = waiting;
        ImageReaderProxy r = reader;
        Integer intent = request.get(CaptureRequest.CONTROL_CAPTURE_INTENT);
        if (n == null || r == null || intent == null || intent != CameraMetadata.CONTROL_CAPTURE_INTENT_STILL_CAPTURE) {
            return;
        }
        waiting = null;
        try {
            CaptureRequest.Builder b = session.getDevice().createCaptureRequest(android.hardware.camera2.CameraDevice.TEMPLATE_STILL_CAPTURE);
            for (CaptureRequest.Key<?> k : request.getKeys()) {
                copy(b, request, k);
            }
            b.set(CaptureRequest.CONTROL_ENABLE_ZSL, false);
            // The driver's sharpening leaves dark blobs next to bright edges in dark frames; the merge sharpens instead
            b.set(CaptureRequest.EDGE_MODE, CameraMetadata.EDGE_MODE_OFF);
            b.addTarget(r.getSurface());
            Integer turn = request.get(CaptureRequest.JPEG_ORIENTATION);
            n.orientation = turn == null ? 0 : turn;
            n.burst = NativeLib.burstCreate(size.getWidth(), size.getHeight(), FRAMES);
            taking = n;
            FRAMES_IN.postDelayed(() -> {
                if (!n.done && n.first == null) {       // the camera was closed: free the frames
                    n.end(false);
                }
            }, 2 * WAIT_MS);
            session.captureBurst(Collections.nCopies(FRAMES, b.build()), new CameraCaptureSession.CaptureCallback() {
                @Override
                public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest q, TotalCaptureResult t) {
                    n.light = "iso " + t.get(CaptureResult.SENSOR_SENSITIVITY) + ", " + t.get(CaptureResult.SENSOR_EXPOSURE_TIME) / 1_000_000 + " ms";
                }

                @Override
                public void onCaptureFailed(CameraCaptureSession s, CaptureRequest q, CaptureFailure f) {
                    n.expected--;
                    n.check();
                }
            }, FRAMES_IN);
        } catch (Exception | LinkageError e) {
            Log.e(Lenses.TAG, "night: no burst", e);
            FRAMES_IN.post(() -> {
                n.expected = 0;
                n.check();
            });
        }
    }

    private static <T> void copy(CaptureRequest.Builder to, CaptureRequest from, CaptureRequest.Key<T> key) {
        try {
            to.set(key, from.get(key));
        } catch (IllegalArgumentException e) {
            Log.d(Lenses.TAG, "night: without " + key.getName());
        }
    }

    // From here on everything but the merge runs on FRAMES_IN

    private void frame(ImageProxy i) {
        List<ImageProxy.Plane> p = i.getPlanes();
        if (NativeLib.burstAddFrame(burst, p.get(0).getBuffer(), p.get(0).getRowStride(), p.get(1).getBuffer(), p.get(2).getBuffer(),
                p.get(1).getRowStride(), p.get(1).getPixelStride())) {
            got++;
        } else {
            expected--;
        }
        check();
    }

    /** The app's own picture */
    @Override
    public void onPictureTaken(Object data, CameraDeviceProxy camera) {
        Looper l = Looper.myLooper();
        caller = l == null ? MERGE : new Handler(l);
        if (!(data instanceof ByteArrayProxy)) {
            app.onPictureTaken(data, camera);
            FRAMES_IN.post(() -> end(false));
            return;
        }
        FRAMES_IN.post(() -> {
            ByteArrayProxy b = (ByteArrayProxy) data;
            first = b.get();
            firstTime = b.getTimeStamp();
            device = camera;
            check();
        });
        FRAMES_IN.postDelayed(() -> {
            if (!done) {
                Log.w(Lenses.TAG, "night: only " + got + " of " + expected + " frames in time");
                end(true);
            }
        }, WAIT_MS);
    }

    private void check() {
        if (!done && first != null && got >= expected) {
            end(true);
        }
    }

    private void end(boolean deliver) {
        done = true;
        if (taking == this) {
            taking = null;
        }
        MERGE.post(() -> {
            byte[] picture = null;
            try {
                picture = deliver && got >= TOO_FEW ? merge() : null;
            } catch (RuntimeException | LinkageError | OutOfMemoryError e) {
                Log.e(Lenses.TAG, "night: merge", e);
            }
            if (burst != 0) {
                NativeLib.burstDestroy(burst);
                burst = 0;
            }
            if (deliver) {
                byte[] out = picture == null ? first : picture;
                int[] wh = Jpeg.size(out);
                caller.post(() -> Finish.deliver(app, new ByteArrayProxy(out, wh[0], wh[1], firstTime), device));
            }
        });
    }

    private byte[] merge() {
        long t0 = SystemClock.elapsedRealtime();
        int w = size.getWidth(), h = size.getHeight();
        Bitmap b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        // As our camera's Night mode merges: its CameraViewModel.captureNight has the reasons for these
        String log = NativeLib.burstProcess(burst, b, 0, 0, 12f, 1f, 90f, 1f, 6f, got, 0, 2f, 2.5f, 2.5f, 0.3f);
        if (log == null) {
            return null;
        }
        long t1 = SystemClock.elapsedRealtime();
        int[] wh = Jpeg.size(first);
        if (wh[0] == h && wh[1] == w && w != h) {       // the driver turned the pixels, not just the note in the file
            Matrix m = new Matrix();
            m.postRotate(orientation);
            Bitmap r = Bitmap.createBitmap(b, 0, 0, w, h, m, false);
            b.recycle();
            b = r;
        }
        ByteArrayOutputStream o = new ByteArrayOutputStream(8 << 20);
        b.compress(Bitmap.CompressFormat.JPEG, 95, o);
        b.recycle();
        byte[] out = Jpeg.withInfoOf(first, o.toByteArray());
        Log.i(Lenses.TAG, "night: " + got + " frames (" + light + ") in " + (t0 - start) + " ms, merged in " + (t1 - t0) + " ms, saved after "
                + (SystemClock.elapsedRealtime() - start) + " ms; " + log);
        return out;
    }
}
