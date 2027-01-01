// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.net.LocalSocket;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Log;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.Semaphore;

/**
 * Camera socket modes 8 (AVC, camera recordings), 9 (HEVC, AirPlay mirroring),
 * and 11 (AVC, real-time low-latency CarPlay / AirPlay screen display).
 * One NV12 frame in, one access unit out, all integers big-endian.
 */
final class VideoEncoderLink {
    static final int MODE_CAMERA_AVC = 8;
    static final int MODE_SCREEN_HEVC = 9;
    static final int MODE_CARPLAY_AVC = 11;
    private static final String TAG = "iDroidEncoder";
    private static final int NV12 = MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar;
    private static final int FLEXIBLE = MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible;
    private final boolean flexible;
    private static final int CARPLAY_FPS = 30;
    // guest/camera/encoder.m gives the camera handshake two seconds. Reserve the last
    // half second for the reply; all candidates share the same time for their probes.
    private static final long CAMERA_PROBE_MS = 1500;
    private final MediaCodec codec;
    private final MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
    private final int width, height, stride, slice;
    private final byte[] pixels;
    private byte[] encoded = new byte[65536];
    private final Semaphore queued = new Semaphore(0);
    private final ArrayDeque<Long> submittedPts = new ArrayDeque<>();
    private final boolean screen;
    private final boolean carplay;
    private final boolean cbr;
    private final int rate;
    private final int targetBits;
    private final int minBits, maxBits;

    static void serve(LocalSocket socket, boolean screen) throws IOException {
        serve(socket, screen ? MODE_SCREEN_HEVC : MODE_CAMERA_AVC, 30);
    }

    static void serve(LocalSocket socket, int mode) throws IOException {
        serve(socket, mode, 30);
    }

    static void serve(LocalSocket socket, int mode, int cameraRate) throws IOException {
        if (Build.VERSION.SDK_INT < 29) return;
        boolean screen = (mode == MODE_SCREEN_HEVC);
        boolean carplay = (mode == MODE_CARPLAY_AVC);
        DataInputStream in = new DataInputStream(new LocalSocketInput(socket.getInputStream()));
        DataOutputStream out = new DataOutputStream(socket.getOutputStream());
        if (screen) {
            // iOS opens its encoder before it has settled the rates, and sends them with the first
            // frame, if that session gets one. Without an encoder here it is told so at once.
            if (!hasHardware(MediaFormat.MIMETYPE_VIDEO_HEVC)) return;
            out.writeInt(1);
            socket.setSoTimeout(0);
        }
        int w;
        try { w = in.readInt(); }
        catch (EOFException e) { return; }  // a session that had no frame
        int h = in.readInt();
        if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || ((w | h) & 1) != 0) return;
        int defaultRate = (cameraRate > 30 && cameraRate <= 240) ? cameraRate : 30;
        int rate = screen ? in.readInt() : (carplay ? CARPLAY_FPS : defaultRate);
        int bits = screen ? in.readInt()
                : (carplay ? AvcProtocol.carPlayBitrate(w, h)
                           : (int) Math.min(Integer.MAX_VALUE, (long) w * h * (rate > 30 ? 14L : 9L)));
        if (rate <= 0 || rate > 240 || bits <= 0) return;
        long deadline = mode == MODE_CAMERA_AVC ? SystemClock.elapsedRealtime() + CAMERA_PROBE_MS : 0;
        String mime = screen ? MediaFormat.MIMETYPE_VIDEO_HEVC : MediaFormat.MIMETYPE_VIDEO_AVC;
        MediaCodecInfo[] infos;
        try {
            infos = new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos();
        } catch (RuntimeException e) {
            Log.w(TAG, "Hardware " + mime + " unavailable", e);
            return;
        }
        byte[] pixels = null;
        // Prefer encoders that support the originally requested bitrate in their existing order,
        // then retry candidates that require clamping into their advertised bitrate range.
        // Keep all existing NV12 choices ahead of the flexible Camera AVC fallback.
        for (int pass = 0; pass < (screen || carplay ? 2 : 4); pass++) {
            boolean allowClamp = (pass & 1) != 0;
            int color = pass < 2 ? NV12 : FLEXIBLE;
            for (MediaCodecInfo entry : infos) {
                MediaCodec codec = null;
                boolean retry = true;
                try {
                    if (!isHardware(entry, mime, color)) continue;
                    MediaCodecInfo.CodecCapabilities caps = entry.getCapabilitiesForType(mime);
                    MediaCodecInfo.VideoCapabilities video = caps.getVideoCapabilities();
                    MediaCodecInfo.EncoderCapabilities enc = caps.getEncoderCapabilities();
                    int cMin = 0, cMax = 0;
                    if (video != null && video.getBitrateRange() != null) {
                        android.util.Range<Integer> range = video.getBitrateRange();
                        cMin = range.getLower();
                        cMax = range.getUpper();
                    }
                    int candidateBits = AvcProtocol.clampBitrate(bits, cMin, cMax);
                    if (!allowClamp && candidateBits != bits) continue;
                    if (allowClamp && candidateBits == bits) continue;
                    MediaFormat format = makeFormat(mime, w, h, rate, candidateBits, screen, carplay);
                    format.setInteger(MediaFormat.KEY_COLOR_FORMAT, color);
                    if (!caps.isFormatSupported(format)) continue;
                    // Real-time screen streams (AirPlay HEVC and CarPlay AVC) use CBR when supported
                    // so rapid map pans or UI animations do not burst past the wireless link budget.
                    boolean useCbr = (screen || carplay) && enc != null && enc.isBitrateModeSupported(
                            MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
                    if (useCbr)
                        format.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
                    if (carplay) format.setInteger(MediaFormat.KEY_OPERATING_RATE, rate);
                    if (deadline != 0 && SystemClock.elapsedRealtime() >= deadline) return;
                    codec = MediaCodec.createByCodecName(entry.getName());
                    codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                    codec.start();
                    // Only camera recordings try another codec after start(). The selected
                    // encoder must take a black frame and return it without looking ahead.
                    retry = mode == MODE_CAMERA_AVC;
                    VideoEncoderLink encoder = new VideoEncoderLink(codec, w, h, rate, candidateBits,
                            screen, carplay, useCbr, cMin, cMax, color == FLEXIBLE, pixels);
                    long startMs = SystemClock.elapsedRealtime();
                    if (pixels == null) {
                        pixels = encoder.pixels;
                        Arrays.fill(pixels, 0, w * h, (byte) 16);
                        Arrays.fill(pixels, w * h, pixels.length, (byte) 128);
                    }
                    byte[][] sets = encoder.probe(deadline);
                    // Even a failed write may have sent part of the parameter sets.
                    retry = false;
                    encoder.record(socket, in, out, sets, startMs);
                    return;
                } catch (IOException | RuntimeException e) {
                    if (!retry) {
                        if (e instanceof IOException) throw (IOException) e;
                        Log.w(TAG, "Hardware " + mime + " failed", e);
                        return;
                    }
                    Log.w(TAG, "Hardware " + entry.getName() + " unavailable", e);
                } finally {
                    if (codec != null) codec.release();
                }
            }
        }
    }

    private static MediaFormat makeFormat(String mime, int w, int h, int rate, int bits,
                                          boolean screen, boolean carplay) {
        MediaFormat format = MediaFormat.createVideoFormat(mime, w, h);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, rate);
        format.setInteger(MediaFormat.KEY_BIT_RATE, bits);
        // Screen mirroring requests keyframes explicitly; CarPlay uses a 5 s fallback cadence
        // (eliminating 1 s IDR bandwidth spikes while still self-healing after packet loss).
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, screen ? -1 : (carplay ? 5 : 1));
        format.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0);
        format.setInteger(MediaFormat.KEY_LATENCY, 0);
        format.setInteger(MediaFormat.KEY_PRIORITY, 0);
        format.setInteger(MediaFormat.KEY_COLOR_STANDARD, (screen || carplay)
                ? MediaFormat.COLOR_STANDARD_BT709 : MediaFormat.COLOR_STANDARD_BT601_NTSC);
        format.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
        format.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
        return format;
    }

    // A hardware encoder of mime that takes the requested input format; the size and the rates are checked on the
    // first frame, which brings them.
    private static boolean isHardware(MediaCodecInfo entry, String mime, int color) {
        if (!entry.isEncoder() || entry.isAlias() || !entry.isHardwareAccelerated() || entry.isSoftwareOnly()
                || !Arrays.asList(entry.getSupportedTypes()).contains(mime))
            return false;
        int[] formats = entry.getCapabilitiesForType(mime).colorFormats;
        return Arrays.stream(formats).anyMatch(c -> c == color);
    }

    private static boolean hasHardware(String mime) {
        try {
            for (MediaCodecInfo entry : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
                try {
                    if (isHardware(entry, mime, NV12)) return true;
                } catch (RuntimeException e) {
                    Log.w(TAG, "Hardware " + entry.getName() + " unavailable", e);
                }
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Hardware " + mime + " unavailable", e);
        }
        return false;
    }

    private VideoEncoderLink(MediaCodec codec, int w, int h, int rate, int targetBits,
                             boolean screen, boolean carplay, boolean cbr, int minBits, int maxBits,
                             boolean flexible, byte[] pixels) throws IOException {
        this.flexible = flexible;
        this.codec = codec;
        this.rate = rate;
        this.targetBits = targetBits;
        this.screen = screen;
        this.carplay = carplay;
        this.cbr = cbr;
        this.minBits = minBits;
        this.maxBits = maxBits;
        width = w;
        height = h;
        MediaFormat layout = codec.getInputFormat();
        stride = layout.getInteger(MediaFormat.KEY_STRIDE, width);
        int rows = layout.getInteger(MediaFormat.KEY_SLICE_HEIGHT, height);
        slice = rows == 0 ? height : rows;
        if (!flexible && (stride < width || slice < height)) throw new IOException("Invalid NV12 layout");
        this.pixels = pixels != null ? pixels : new byte[w * h * 3 / 2];
    }

    private byte[][] probe(long deadline) throws IOException {
        submit(0, deadline);
        receive(0, deadline);
        MediaFormat output = codec.getOutputFormat();
        return screen ? parameterSets(output.getByteBuffer("csd-0"), 32, 33, 34)
                : AvcProtocol.encoderParameterSets(output.getByteBuffer("csd-0"), output.getByteBuffer("csd-1"));
    }

    private void record(LocalSocket socket, DataInputStream in, DataOutputStream out,
                        byte[][] sets, long startMs) throws IOException {
        for (byte[] set : sets) out.writeInt(set.length);
        for (byte[] set : sets) out.write(set);
        // CameraLink bounds the handshake. A paused session can be idle for longer.
        socket.setSoTimeout(0);
        if (carplay) {
            Log.i(TAG, codec.getName() + " ready " + width + "x" + height
                    + " @" + rate + "fps " + (targetBits / 1000) + "kbps "
                    + (cbr ? "CBR" : "default") + " BT709");
        } else {
            Log.i(TAG, codec.getName() + " ready " + width + "x" + height + " @" + rate + "fps");
        }
        // Let the next input reach MediaCodec while the previous frame is encoding.
        Thread writer = new Thread(() -> drain(socket, out, startMs), "video-encoder");
        writer.start();
        try {
            int frames = 0;
            long lastPtsUs = 0;
            long lastFrameNs = 0;
            int request;
            while ((request = in.read()) >= 0) {
                int bits = screen ? in.readInt() : 0;  // a new rate, or 0 for the one it has
                Bundle change = new Bundle();
                if (frames == 0 || request != 0) change.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                if (bits > 0)
                    change.putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE,
                            AvcProtocol.clampBitrate(bits, minBits, maxBits));
                if (!change.isEmpty()) codec.setParameters(change);
                in.readFully(pixels);
                long ptsUs;
                if (carplay) {
                    long nowNs = System.nanoTime();
                    long elapsedUs = (frames == 0) ? (1_000_000L / rate) : (nowNs - lastFrameNs) / 1000L;
                    ptsUs = AvcProtocol.nextCarPlayPtsUs(lastPtsUs, elapsedUs);
                    lastPtsUs = ptsUs;
                    lastFrameNs = nowNs;
                    ++frames;
                } else {
                    ptsUs = ++frames * 1000000L / rate;  // the codec shares its bits out by these
                }
                synchronized (submittedPts) {
                    submittedPts.addLast(ptsUs);
                }
                submit(ptsUs, 0);
                queued.release();
            }
        } finally {
            // The guest waits for every reply before closing the stream.
            writer.interrupt();
            try { writer.join(); }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        }
    }

    private void drain(LocalSocket socket, DataOutputStream out, long startMs) {
        int frames = 0;
        int idrFrames = 0;
        long totalBytes = 0;
        try {
            while (true) {
                queued.acquire();
                long ptsUs;
                synchronized (submittedPts) {
                    Long next = submittedPts.pollFirst();
                    if (next == null) throw new IOException("Missing encoder timestamp");
                    ptsUs = next;
                }
                receive(ptsUs, 0);
                ++frames;
                totalBytes += info.size;
                boolean key = (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                if (key) ++idrFrames;
                if (frames == 1 && !key) throw new IOException("The stream needs an IDR");
                out.writeInt(key ? info.size : -info.size);
                out.write(encoded, 0, info.size);
            }
        } catch (InterruptedException done) {
            Thread.currentThread().interrupt();
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "Output failed", e);
            try { socket.shutdownInput(); } catch (IOException ignored) {}
        } finally {
            if (carplay) {
                long elapsedMs = Math.max(1L, SystemClock.elapsedRealtime() - startMs);
                String avgFps = String.format(Locale.US, "%.1f", frames * 1000.0 / elapsedMs);
                long avgKbps = (totalBytes * 8L) / elapsedMs;
                Log.i(TAG, codec.getName() + " encoded " + frames + " frames ("
                        + (elapsedMs / 1000L) + "s avgFps=" + avgFps
                        + " avgKbps=" + avgKbps + " idr=" + idrFrames + ")");
            } else {
                Log.i(TAG, codec.getName() + " encoded " + frames + " frames");
            }
        }
    }

    private static long waitUs(long deadline) throws IOException {
        if (deadline == 0) return 500_000;
        long left = deadline - SystemClock.elapsedRealtime();
        if (left <= 0) throw new IOException("Camera encoder probe timed out");
        return Math.min(left, 500) * 1000;
    }

    private void submit(long pts, long deadline) throws IOException {
        int index = codec.dequeueInputBuffer(waitUs(deadline));
        if (index < 0) throw new IOException("Input stalled");
        if (flexible) {
            // getInputImage invalidates this buffer view. Save the full writable range
            // first, including any padding between the luma and chroma planes.
            ByteBuffer input = codec.getInputBuffer(index);
            int size = AvcProtocol.flexibleInputSize(input, pixels.length);
            int offset = input.position();
            Image image = codec.getInputImage(index);
            if (image == null) throw new IOException("Missing flexible YUV input image");
            Image.Plane[] planes = image.getPlanes();
            if (planes.length != 3) throw new IOException("Expected Y, U and V input planes");
            for (int i = 0; i < planes.length; i++) {
                Image.Plane plane = planes[i];
                AvcProtocol.copyPlane(pixels, width, height, i, plane.getBuffer(),
                        plane.getRowStride(), plane.getPixelStride());
            }
            codec.queueInputBuffer(index, offset, size, pts, 0);
            return;
        }
        ByteBuffer buffer = codec.getInputBuffer(index);
        if (stride == width && slice == height) {
            buffer.put(pixels);
        } else {
            for (int y = 0; y < height * 3 / 2; y++) {
                buffer.position((y < height ? y : slice + y - height) * stride);
                buffer.put(pixels, y * width, width);
            }
        }
        codec.queueInputBuffer(index, 0, buffer.position(), pts, 0);
    }

    static byte[] copyOutput(ByteBuffer out, MediaCodec.BufferInfo info, byte[] dst) throws IOException {
        if (out == null) throw new IOException("Missing encoder output buffer");
        if (info.size <= 0 || out.remaining() < info.size)
            throw new IOException("Invalid encoder output bounds");
        if (info.size > dst.length) dst = new byte[info.size];
        out.get(dst, 0, info.size);
        return dst;
    }

    private void receive(long pts, long deadline) throws IOException {
        for (;;) {
            int index = codec.dequeueOutputBuffer(info, waitUs(deadline));
            if (index == MediaCodec.INFO_TRY_AGAIN_LATER) throw new IOException("Output stalled");
            if (index < 0) continue;
            try {
                if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) continue;
                if (info.size <= 0 || info.presentationTimeUs != pts) throw new IOException("Delayed output");
                encoded = copyOutput(codec.getOutputBuffer(index), info, encoded);
                return;
            } finally {
                codec.releaseOutputBuffer(index, false);
            }
        }
    }

    /** HEVC's VPS, SPS and PPS, which MediaCodec gives as one Annex B buffer. */
    private static byte[][] parameterSets(ByteBuffer data, int... types) throws IOException {
        if (data == null) throw new IOException("No HEVC parameter sets");
        byte[] all = new byte[data.remaining()];
        data.get(all);
        byte[][] sets = new byte[types.length][];
        for (int at = startCode(all, 0); at < all.length; ) {
            int begin = at + 3, end = startCode(all, begin);
            at = end;
            // A four-byte start code's first zero is not the previous unit's.
            while (end > begin && all[end - 1] == 0) --end;
            if (end == begin) continue;
            int type = all[begin] >> 1 & 63;
            for (int i = 0; i < types.length; i++)
                if (type == types[i] && sets[i] == null) sets[i] = Arrays.copyOfRange(all, begin, end);
        }
        for (byte[] set : sets) if (set == null) throw new IOException("Incomplete HEVC parameter sets");
        return sets;
    }

    private static int startCode(byte[] bytes, int from) {
        for (int i = from; i + 3 <= bytes.length; i++)
            if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) return i;
        return bytes.length;
    }
}
