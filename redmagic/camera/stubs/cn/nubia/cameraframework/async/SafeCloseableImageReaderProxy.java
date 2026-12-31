package cn.nubia.cameraframework.async;
public interface SafeCloseableImageReaderProxy {
    interface OnImageAvailableListener { void onImageAvailable(SafeCloseableImageReaderProxy reader); }
    ImageProxy acquireNextImage();
}
