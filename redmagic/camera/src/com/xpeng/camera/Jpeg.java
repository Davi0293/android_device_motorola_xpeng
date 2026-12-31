package com.xpeng.camera;

import java.io.ByteArrayOutputStream;

/** The little that Night needs from JPEG files */
final class Jpeg {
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
        for (int i = 2; i + 10 < info.length && (info[i] & 255) == 0xff && (info[i + 1] & 255) != 0xda; i += 2 + length(info, i)) {
            if ((info[i + 1] & 255) == 0xe1 && info[i + 4] == 'E' && info[i + 5] == 'x' && info[i + 6] == 'i' && info[i + 7] == 'f') {
                int from = 2;
                if ((picture[2] & 255) == 0xff && (picture[3] & 255) == 0xe0) {
                    from += 2 + length(picture, 2);     // its own header (JFIF), which EXIF replaces
                }
                ByteArrayOutputStream o = new ByteArrayOutputStream(picture.length + length(info, i) + 2);
                o.write(picture, 0, 2);
                o.write(info, i, 2 + length(info, i));
                o.write(picture, from, picture.length - from);
                return o.toByteArray();
            }
        }
        return picture;
    }

    private static int length(byte[] j, int i) {
        return (j[i + 2] & 255) << 8 | j[i + 3] & 255;
    }
}
