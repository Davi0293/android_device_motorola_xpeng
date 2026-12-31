package com.xpeng.camera;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** The little that Night, Finish and Zoom need from JPEG files */
final class Jpeg {
    private static final int EXIF_PART = 0x8769, ZOOM = 0xa404, RATIONAL = 5;

    /** Width and height as stored */
    static int[] size(byte[] j) {
        for (int i = 2; i + 9 < j.length && (j[i] & 255) == 0xff; i += 2 + length(j, i)) {
            int m = j[i + 1] & 255;
            if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
                return new int[] {(j[i + 7] & 255) << 8 | j[i + 8] & 255, (j[i + 5] & 255) << 8 | j[i + 6] & 255};
            }
        }
        return new int[] {0, 0};
    }

    /** The picture of one file with the photo information (EXIF) of another */
    static byte[] withInfoOf(byte[] info, byte[] picture) {
        int i = exif(info);
        if (i < 0) {
            return picture;
        }
        ByteArrayOutputStream o = new ByteArrayOutputStream(picture.length + length(info, i) + 2);
        o.write(picture, 0, 2);
        o.write(info, i, 2 + length(info, i));
        int from = afterHeader(picture);
        o.write(picture, from, picture.length - from);
        return o.toByteArray();
    }

    /** A file with another picture in it: everything that comes before and after the picture stays, such as a moving photo's video */
    static byte[] withPicture(byte[] file, byte[] picture) {
        ByteArrayOutputStream o = new ByteArrayOutputStream(picture.length + (1 << 17));
        o.write(picture, 0, 2);
        int i = 2;
        for (; (file[i + 1] & 255) != 0xda; i += 2 + length(file, i)) {
            int m = file[i + 1] & 255;
            if ((file[i] & 255) != 0xff) {
                throw new IllegalArgumentException("not a JPEG file");
            }
            if (m >= 0xe0 && m <= 0xef || m == 0xfe) {
                o.write(file, i, 2 + length(file, i));
            }
        }
        int from = afterHeader(picture);
        o.write(picture, from, picture.length - from);
        for (i += 2 + length(file, i); (file[i] & 255) != 0xff || (file[i + 1] & 255) != 0xd9; ) {
            int m = file[i + 1] & 255;
            i += (file[i] & 255) != 0xff ? 1 : m == 0 || m >= 0xd0 && m <= 0xd7 ? 2 : m == 0xff ? 1 : 2 + length(file, i);
        }
        o.write(file, i + 2, file.length - i - 2);
        return o.toByteArray();
    }

    /** The digital zoom in the photo information as a fraction, or null */
    static int[] zoom(byte[] j) {
        ByteBuffer at = zoomIn(j);
        return at == null ? null : new int[] {at.getInt(), at.getInt()};
    }

    /** Changes it in place, if the file has one */
    static boolean zoom(byte[] j, int over, int under) {
        ByteBuffer at = zoomIn(j);
        if (at == null) {
            return false;
        }
        at.putInt(over).putInt(under);
        return true;
    }

    private static ByteBuffer zoomIn(byte[] j) {
        try {
            int i = exif(j);
            if (i < 0) {
                return null;
            }
            ByteBuffer t = ByteBuffer.wrap(j, i + 10, length(j, i) - 8).slice();
            t.order(t.get(0) == 'I' ? ByteOrder.LITTLE_ENDIAN : ByteOrder.BIG_ENDIAN);
            int part = entry(t, t.getInt(4), EXIF_PART), zoom = part < 0 ? -1 : entry(t, t.getInt(part + 8), ZOOM);
            if (zoom < 0 || t.getShort(zoom + 2) != RATIONAL || t.getInt(zoom + 8) + 8 > t.limit()) {
                return null;
            }
            t.position(t.getInt(zoom + 8));
            return t;
        } catch (IndexOutOfBoundsException | IllegalArgumentException broken) {
            return null;
        }
    }

    private static int entry(ByteBuffer t, int list, int tag) {
        for (int k = 0, n = t.getShort(list) & 0xffff, e = list + 2; k < n; k++, e += 12) {
            if ((t.getShort(e) & 0xffff) == tag) {
                return e;
            }
        }
        return -1;
    }

    /** Where the photo information is, or -1 */
    private static int exif(byte[] j) {
        for (int i = 2; i + 10 < j.length && (j[i] & 255) == 0xff && (j[i + 1] & 255) != 0xda; i += 2 + length(j, i)) {
            if ((j[i + 1] & 255) == 0xe1 && j[i + 4] == 'E' && j[i + 5] == 'x' && j[i + 6] == 'i' && j[i + 7] == 'f') {
                return i;
            }
        }
        return -1;
    }

    /** A new picture's own header (JFIF) gives way to the photo information. */
    private static int afterHeader(byte[] picture) {
        return (picture[2] & 255) == 0xff && (picture[3] & 255) == 0xe0 ? 4 + length(picture, 2) : 2;
    }

    private static int length(byte[] j, int i) {
        return (j[i + 2] & 255) << 8 | j[i + 3] & 255;
    }
}
