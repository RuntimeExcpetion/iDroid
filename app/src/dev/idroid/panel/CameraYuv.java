// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;

/** Packs Camera2 YUV_420_888 into the guest's NV12 frame. One scratch buffer per reader. */
final class CameraYuv {
    private static final int ROWS = 16;
    private final int width, height, rotation;
    private final byte[] scratch;

    CameraYuv(int width, int height, int rotation) {
        this.width = width;
        this.height = height;
        this.rotation = rotation;
        scratch = new byte[width * (rotation == 90 || rotation == 270 ? ROWS : 2)];
    }

    void copy(byte[] dst, int start, ByteBuffer y, int yRow, int yPixel,
              ByteBuffer u, int uRow, int uPixel, ByteBuffer v, int vRow, int vPixel) {
        int uv = start + width * height;
        plane(y, yRow, yPixel, dst, start, width, height, 1);
        if ((rotation == 0 || rotation == 180) && uPixel == vPixel && (uPixel == 1 || uPixel == 2)) {
            chroma(u, uRow, v, vRow, uPixel, dst, uv);
        } else {
            plane(u, uRow, uPixel, dst, uv, width / 2, height / 2, 2);
            plane(v, vRow, vPixel, dst, uv + 1, width / 2, height / 2, 2);
        }
    }

    // Unrotated decoder output only, after isInterleavedNv12. The U view may end
    // at the final Cb, so read the last Cr from V even when the rows are packed.
    void copyNv12Direct(byte[] dst, int start, ByteBuffer y, int yRow,
                        ByteBuffer u, int uRow, ByteBuffer v, int vRow) {
        plane(y, yRow, 1, dst, start, width, height, 1);
        int uv = start + width * height;
        int pu = u.position(), pv = v.position();
        int halfH = height / 2;
        if (uRow == width && vRow == width) {
            int total = width * halfH;
            u.get(dst, uv, total - 1);
            dst[uv + total - 1] = v.get(pv + total - 2);
            return;
        }
        int rowBulk = width - 1;
        for (int row = 0; row < halfH; row++) {
            u.position(pu + row * uRow);
            u.get(dst, uv + row * width, rowBulk);
            dst[uv + row * width + rowBulk] = v.get(pv + row * vRow + width - 2);
        }
    }

    // On ART, DirectByteBuffer.equals can make two JNI calls per chroma byte.
    // Check the same span in one call, including non-aliasing views and padding.
    private static native boolean sameBytes(ByteBuffer a, int first, ByteBuffer b, int second, int length);

    // A stride and a few samples cannot distinguish NV12 from separate planes
    // with flat regions. Check every byte used in place of V, without moving
    // either input view. Equal contents suffice; aliasing is not required.
    static boolean isInterleavedNv12(ByteBuffer u, int uRow, int uPixel,
                                     ByteBuffer v, int vRow, int vPixel, int width, int height,
                                     boolean nativeAvailable) {
        if (uPixel != 2 || vPixel != 2 || uRow != vRow || uRow < width || width < 4 || height < 4)
            return false;
        long span = (long) (height / 2 - 1) * uRow + width - 1;
        if (span > u.remaining() || span > v.remaining()) return false;
        if (nativeAvailable && u.isDirect() && v.isDirect())
            return sameBytes(u, u.position() + 1, v, v.position(), (int) span - 1);
        ByteBuffer fromU = u.duplicate(), fromV = v.duplicate();
        fromU.position(u.position() + 1);
        fromU.limit(u.position() + (int) span);
        fromV.limit(v.position() + (int) span - 1);
        return fromU.equals(fromV);
    }

    private void chroma(ByteBuffer u, int uRow, ByteBuffer v, int vRow, int pixel, byte[] dst, int at) {
        // A pixel stride of two doesn't guarantee shared storage or the order of U and V.
        // 最后一行可能没有尾部填充，只读到该平面的最后一个采样点。
        int count = (width / 2 - 1) * pixel + 1;
        int pu = u.position(), pv = v.position();
        if (rotation == 180) at += width * (height / 2 - 1);
        for (int row = 0; row < height / 2; row++) {
            u.position(pu + row * uRow);
            v.position(pv + row * vRow);
            u.get(scratch, 0, count);
            v.get(scratch, width, count);
            if (rotation == 180) {
                for (int x = 0, i = count - 1; x < width; x += 2, i -= pixel) {
                    dst[at + x] = scratch[i];
                    dst[at + x + 1] = scratch[width + i];
                }
            } else if (pixel == 2) {
                for (int x = 0; x < width; x += 2) {
                    dst[at + x] = scratch[x];
                    dst[at + x + 1] = scratch[width + x];
                }
            } else {
                for (int x = 0; x < width / 2; x++) {
                    dst[at + 2 * x] = scratch[x];
                    dst[at + 2 * x + 1] = scratch[width + x];
                }
            }
            at += rotation == 180 ? -width : width;
        }
    }

    private void plane(ByteBuffer src, int row, int pixel, byte[] dst, int at, int w, int h, int step) {
        int first = src.position(), count = (w - 1) * pixel + 1;
        int dx = step, dy = w * step;
        switch (rotation) {
            case 90:  at += (h - 1) * step; dx = h * step; dy = -step; break;
            case 180: at += (w * h - 1) * step; dx = -step; dy = -w * step; break;
            case 270: at += (w - 1) * h * step; dx = -h * step; dy = step; break;
        }
        if (rotation == 0 && step == 1 && pixel == 1) {
            if (row == w) {
                src.get(dst, at, w * h);
                return;
            }
            for (int y = 0; y < h; y++) {
                src.position(first + row * y);
                src.get(dst, at + w * y, w);
            }
            return;
        }
        if (rotation == 180 && step == 1 && pixel == 1) {
            for (int y = 0; y < h; y++) {
                src.position(first + row * y);
                src.get(scratch, 0, w);
                // Reverse eight luma samples per iteration. A camera row can end mid-group.
                int x = 0;
                for (; x <= w - 8; x += 8) {
                    dst[at - x] = scratch[x];
                    dst[at - x - 1] = scratch[x + 1];
                    dst[at - x - 2] = scratch[x + 2];
                    dst[at - x - 3] = scratch[x + 3];
                    dst[at - x - 4] = scratch[x + 4];
                    dst[at - x - 5] = scratch[x + 5];
                    dst[at - x - 6] = scratch[x + 6];
                    dst[at - x - 7] = scratch[x + 7];
                }
                for (; x < w; x++) dst[at - x] = scratch[x];
                at -= w;
            }
            return;
        }
        int rows = rotation == 90 || rotation == 270 ? ROWS : 1;
        if (count > width) {
            for (int y = 0; y < h; y++, at += dy) {
                int base = first + y * row;
                for (int x = 0; x < w; x++) dst[at + dx * x] = src.get(base + x * pixel);
            }
            return;
        }
        // For a quarter turn, consecutive source rows become adjacent output columns.
        for (int top = 0; top < h; top += rows) {
            int n = Math.min(h - top, rows);
            if (row == width && count == width) {
                src.position(first + top * row);
                src.get(scratch, 0, n * width);
            } else {
                for (int y = 0; y < n; y++) {
                    src.position(first + (top + y) * row);
                    src.get(scratch, y * width, count);
                }
            }
            for (int x = 0; x < w; x++) {
                int out = at + dx * x, in = x * pixel;
                for (int y = 0; y < n; y++, out += dy, in += width) dst[out] = scratch[in];
            }
            at += dy * n;
        }
    }

    /** EXIF orientation tag rotation in clockwise degrees (matching android.media.ExifInterface). */
    static int exifRotationDegrees(int exifOrientation) {
        switch (exifOrientation) {
            case 6: // ORIENTATION_ROTATE_90
            case 7: // ORIENTATION_TRANSVERSE
                return 90;
            case 3: // ORIENTATION_ROTATE_180
            case 4: // ORIENTATION_FLIP_VERTICAL
                return 180;
            case 8: // ORIENTATION_ROTATE_270
            case 5: // ORIENTATION_TRANSPOSE
                return 270;
            default:
                return 0;
        }
    }

    /** Whether the EXIF orientation tag includes a horizontal mirror before rotation. */
    static boolean exifFlipHorizontal(int exifOrientation) {
        return exifOrientation == 2 || exifOrientation == 4
                || exifOrientation == 5 || exifOrientation == 7;
    }

    /**
     * Converts two consecutive ARGB_8888 rows of even width {@code w} into two Y rows and
     * one interleaved CbCr row using video-range (420v) ITU-R BT.601 coefficients
     * (Y in [16, 235], Cb/Cr in [16, 240]) to match the guest's StillImage format.
     */
    static void argbRowPairToNv12(int[] twoRows, int w, byte[] dst, int yOff, int uvOff) {
        int yOff2 = yOff + w;
        for (int x = 0; x < w; x += 2) {
            writeQuadToNv12(
                    twoRows[x], twoRows[x + 1],
                    twoRows[w + x], twoRows[w + x + 1],
                    dst, yOff + x, yOff2 + x, uvOff + x);
        }
    }

    /**
     * Converts two consecutive ARGB_8888 source rows ({@code srcY} in {@code twoRows[0..w)} and
     * {@code srcY + 1} in {@code twoRows[w..2*w)}) into two Y rows and one interleaved CbCr row
     * rotated 180 degrees in place, avoiding an intermediate full-frame bitmap copy on front
     * cameras whose sensor orientation is 270 degrees ({@code copyRotation = 180}).
     */
    static void argbRowPairToNv12Rotated180(int[] twoRows, int w, byte[] dst, int yOff, int uvOff) {
        int yOff2 = yOff + w;
        int topEnd = 2 * w - 1;
        int botEnd = w - 1;
        for (int x = 0; x < w; x += 2) {
            writeQuadToNv12(
                    twoRows[topEnd - x], twoRows[topEnd - x - 1],
                    twoRows[botEnd - x], twoRows[botEnd - x - 1],
                    dst, yOff + x, yOff2 + x, uvOff + x);
        }
    }

    private static void writeQuadToNv12(int p00, int p01, int p10, int p11,
                                        byte[] dst, int yOff, int yOff2, int uvOff) {
        int r00 = (p00 >> 16) & 0xff, g00 = (p00 >> 8) & 0xff, b00 = p00 & 0xff;
        int r01 = (p01 >> 16) & 0xff, g01 = (p01 >> 8) & 0xff, b01 = p01 & 0xff;
        int r10 = (p10 >> 16) & 0xff, g10 = (p10 >> 8) & 0xff, b10 = p10 & 0xff;
        int r11 = (p11 >> 16) & 0xff, g11 = (p11 >> 8) & 0xff, b11 = p11 & 0xff;

        dst[yOff] = (byte) luma(r00, g00, b00);
        dst[yOff + 1] = (byte) luma(r01, g01, b01);
        dst[yOff2] = (byte) luma(r10, g10, b10);
        dst[yOff2 + 1] = (byte) luma(r11, g11, b11);

        int ra = (r00 + r01 + r10 + r11 + 2) >> 2;
        int ga = (g00 + g01 + g10 + g11 + 2) >> 2;
        int ba = (b00 + b01 + b10 + b11 + 2) >> 2;

        int cb = ((-9714 * ra - 19070 * ga + 28784 * ba + 32768) >> 16) + 128;
        int cr = ((28784 * ra - 24103 * ga - 4681 * ba + 32768) >> 16) + 128;

        dst[uvOff] = (byte) clampRange(cb, 16, 240);
        dst[uvOff + 1] = (byte) clampRange(cr, 16, 240);
    }

    private static int luma(int r, int g, int b) {
        return clampRange(16 + ((16829 * r + 33039 * g + 6416 * b + 32768) >> 16), 16, 235);
    }

    private static int clampRange(int v, int lo, int hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }
}
