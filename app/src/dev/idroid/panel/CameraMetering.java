// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** A tap region relative to the active array's top left. */
final class CameraMetering {
    static final int CLEAR_POINT = 2;

    // Lives with the socket client across Camera2 session restarts.
    static final class Point {
        int command, cropWidth, cropHeight;

        // A zoom reprojects the current point into a new crop on each
        // frame. Update the regions without restarting the AF scan.
        // An explicit second tap at the same place still requests focus.
        boolean update(int value, int width, int height) {
            boolean cropOnly = value == command && (width != cropWidth || height != cropHeight);
            command = value == CLEAR_POINT ? 0 : value;
            cropWidth = width;
            cropHeight = height;
            return hasPoint() && !cropOnly;
        }

        boolean hasPoint() { return command != 0; }
    }

    final int left, top, size;

    static boolean hasMode(int[] modes, int wanted) {
        if (modes != null) for (int mode : modes) if (mode == wanted) return true;
        return false;
    }

    CameraMetering(int sensorW, int sensorH, int width, int height,
                   int cropW, int cropH, int rotation, int point) {
        // Match fill_nv12's even origin in the delivered image.
        cropW = Math.min(width, cropW);
        cropH = Math.min(height, cropH);
        int x = ((width - cropW) / 2) & ~1, y = ((height - cropH) / 2) & ~1;
        double u = ((point >> 3) & 15) / 15.0, v = (point & 7) / 7.0;
        // Undo scaler or software rotation for both the crop and the tap.
        for (int angle = rotation; angle > 0; angle -= 90) {
            int oldX = x, oldWidth = width, oldCrop = cropW;
            x = y;
            y = oldWidth - oldX - oldCrop;
            width = height;
            height = oldWidth;
            cropW = cropH;
            cropH = oldCrop;
            double oldU = u;
            u = v;
            v = 1 - oldU;
        }
        // Camera2 center-crops the active array to the stream aspect.
        double scale = Math.min((double)sensorW / width, (double)sensorH / height);
        size = Math.max(1, (int)Math.min(Math.min(sensorW, sensorH) / 8, Math.min(cropW, cropH) * scale));
        left = origin(sensorW, width, x, cropW, scale, u);
        top = origin(sensorH, height, y, cropH, scale, v);
    }

    private int origin(int sensor, int frame, int offset, int crop, double scale, double tap) {
        double start = (sensor - frame * scale) / 2 + offset * scale;
        double span = crop * scale;
        double position = start + Math.max(0, Math.min(span - size, tap * span - size / 2.0));
        return Math.max(0, Math.min(sensor - size, (int)Math.round(position)));
    }
}
