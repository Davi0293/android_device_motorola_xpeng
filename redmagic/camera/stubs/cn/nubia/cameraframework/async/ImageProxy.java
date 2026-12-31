package cn.nubia.cameraframework.async;
public interface ImageProxy {
    interface Plane { java.nio.ByteBuffer getBuffer(); int getPixelStride(); int getRowStride(); }
    void close(); int getWidth(); int getHeight(); long getTimestamp(); java.util.List<Plane> getPlanes();
}
