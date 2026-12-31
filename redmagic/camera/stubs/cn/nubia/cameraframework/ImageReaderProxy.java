package cn.nubia.cameraframework;
import cn.nubia.cameraframework.async.SafeCloseableImageReaderProxy;
public class ImageReaderProxy extends SurfaceProxy {
    public ImageReaderProxy(int width, int height, int format, int maxImages) {}
    public android.view.Surface getSurface() { return null; }
    public void setOnImageAvailableListener(SafeCloseableImageReaderProxy.OnImageAvailableListener l, android.os.Handler h) {}
}
