# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify CameraLink listener lifecycle and lens changes on a live stream."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

PURE_SOURCES = [
    "CameraFlash.java",
    "CameraLensGeometry.java",
    "CameraLink.java",
    "CameraMetering.java",
    "CameraSelection.java",
    "CameraYuv.java",
    "LocalSocketInput.java",
    "TorchLinkState.java",
]

STUBS = {
    "android.Manifest": """
        public static class permission {
            public static final String CAMERA = "android.permission.CAMERA";
        }
    """,
    "android.content.pm.PackageManager": "public static final int PERMISSION_GRANTED = 0;",
    "android.content.Context": """
        public static final int MODE_PRIVATE = 0;
        public android.hardware.camera2.CameraManager cameraManager =
                new android.hardware.camera2.CameraManager();
        public int checkSelfPermission(String p) { return -1; }
        public Context getApplicationContext() { return this; }
        public <T> T getSystemService(Class<T> type) {
            if (type == android.hardware.camera2.CameraManager.class) return type.cast(cameraManager);
            return null;
        }
        public android.content.SharedPreferences getSharedPreferences(String n, int m) {
            return new android.content.SharedPreferences();
        }
        public android.content.res.Resources getResources() {
            return new android.content.res.Resources();
        }
        public java.io.File getFilesDir() { return new java.io.File("."); }
    """,
    "android.content.res.Resources": """
        public android.util.DisplayMetrics getDisplayMetrics() {
            return new android.util.DisplayMetrics();
        }
    """,
    "android.widget.Toast": """
        public static final int LENGTH_LONG = 1;
        public static Toast makeText(android.content.Context c, int id, int d) { return new Toast(); }
        public void show() {}
    """,
    "dev.idroid.panel.R": """
        public static class string {
            public static final int camera_permission_off = 1;
        }
    """,
    "android.content.SharedPreferences": """
        public boolean getBoolean(String k, boolean d) { return d; }
        public Editor edit() { return new Editor(); }
        public static class Editor {
            public Editor putBoolean(String k, boolean v) { return this; }
            public void apply() {}
        }
    """,
    "android.app.Activity": """
        extends android.content.Context
        public void runOnUiThread(Runnable r) { r.run(); }
        public void requestPermissions(String[] p, int code) {}
        public android.view.WindowManager getWindowManager() { return null; }
    """,
    "android.app.ActivityManager": """
        public static class MemoryInfo { public long totalMem; public long availMem; }
        public void getMemoryInfo(MemoryInfo out) {}
    """,
    "android.view.WindowManager": "public android.view.Display getDefaultDisplay() { return null; }",
    "android.view.Display": """
        public static final int DEFAULT_DISPLAY = 0;
        public static class Mode {
            public int getPhysicalWidth() { return 0; }
            public int getPhysicalHeight() { return 0; }
        }
        public Mode getMode() { return new Mode(); }
        public int getRotation() { return 0; }
        public void getRealMetrics(android.util.DisplayMetrics m) {}
    """,
    "android.view.Surface": """
        public static final int ROTATION_0 = 0, ROTATION_90 = 1, ROTATION_180 = 2, ROTATION_270 = 3;
    """,
    "android.hardware.display.DisplayManager": """
        public android.view.Display getDisplay(int id) { return null; }
    """,
    "android.util.DisplayMetrics": "public int widthPixels, heightPixels;",
    "android.util.Log": """
        public static final int DEBUG = 3;
        public static boolean isLoggable(String tag, int level) { return false; }
        public static int v(String t, String s) { return 0; }
        public static int d(String t, String s) { return 0; }
        public static int i(String t, String s) { return 0; }
        public static int w(String t, String s) { return 0; }
        public static int w(String t, String s, Throwable e) { return 0; }
        public static int e(String t, String s) { return 0; }
        public static int e(String t, String s, Throwable e) { return 0; }
    """,
    "android.util.Range": """
        <T extends Comparable<? super T>>
        private final T lo, hi;
        public Range(T lo, T hi) { this.lo = lo; this.hi = hi; }
        public T getLower() { return lo; }
        public T getUpper() { return hi; }
        public boolean contains(T value) { return lo.compareTo(value) <= 0 && value.compareTo(hi) <= 0; }
        public T clamp(T value) {
            if (value.compareTo(lo) < 0) return lo;
            if (value.compareTo(hi) > 0) return hi;
            return value;
        }
    """,
    "android.util.Rational": """
        private final int num, den;
        public Rational(int num, int den) { this.num = num; this.den = den; }
        public float floatValue() { return den == 0 ? 0f : (float) num / den; }
        public double doubleValue() { return den == 0 ? 0d : (double) num / den; }
    """,
    "android.util.Size": """
        private final int w, h;
        public Size(int w, int h) { this.w = w; this.h = h; }
        public int getWidth() { return w; }
        public int getHeight() { return h; }
        public boolean equals(Object o) { return o instanceof Size && ((Size)o).w == w && ((Size)o).h == h; }
        public int hashCode() { return 31 * w + h; }
    """,
    "android.util.SizeF": """
        private final float w, h;
        public SizeF(float w, float h) { this.w = w; this.h = h; }
        public float getWidth() { return w; }
        public float getHeight() { return h; }
    """,
    "android.graphics.ImageFormat": "public static final int YUV_420_888 = 35, JPEG = 256;",
    "android.graphics.Rect": """
        public int left, top, right, bottom;
        public Rect() {}
        public Rect(int l, int t, int r, int b) { left = l; top = t; right = r; bottom = b; }
        public boolean isEmpty() { return left >= right || top >= bottom; }
        public boolean contains(Rect other) {
            return !isEmpty() && left <= other.left && top <= other.top
                    && right >= other.right && bottom >= other.bottom;
        }
        public int width() { return right - left; }
        public int height() { return bottom - top; }
    """,
    "android.media.Image": """
        implements AutoCloseable
        public static abstract class Plane {
            public abstract java.nio.ByteBuffer getBuffer();
            public abstract int getRowStride();
            public abstract int getPixelStride();
        }
        public int getWidth() { return 0; }
        public int getHeight() { return 0; }
        public int getFormat() { return 0; }
        public long getTimestamp() { return 0; }
        public Plane[] getPlanes() { return new Plane[0]; }
        public void close() {}
    """,
    "android.media.ImageReader": """
        public interface OnImageAvailableListener { void onImageAvailable(ImageReader reader); }
        private int width, height;
        private OnImageAvailableListener listener;
        private Image queued;
        public static ImageReader preview, still;
        public static ImageReader newInstance(int w, int h, int fmt, int max) {
            ImageReader r = new ImageReader();
            r.width = w;
            r.height = h;
            if (max == 3) preview = r; else still = r;
            return r;
        }
        public int getWidth() { return width; }
        public int getHeight() { return height; }
        public android.view.Surface getSurface() { return new android.view.Surface(); }
        public void setOnImageAvailableListener(OnImageAvailableListener l, android.os.Handler h) { listener = l; }
        public Image acquireLatestImage() { return acquireNextImage(); }
        public Image acquireNextImage() { Image image = queued; queued = null; return image; }
        public void emit() {
            queued = new Image() {
                Plane plane(int w, int h) {
                    return new Plane() {
                        public java.nio.ByteBuffer getBuffer() { return java.nio.ByteBuffer.allocate(w * h); }
                        public int getRowStride() { return w; }
                        public int getPixelStride() { return 1; }
                    };
                }
                public Plane[] getPlanes() {
                    return new Plane[]{plane(width, height), plane(width/2, height/2), plane(width/2, height/2)};
                }
            };
            listener.onImageAvailable(this);
        }
        public void close() {}
    """,
    "android.os.Build": """
        public static class VERSION { public static final int SDK_INT = 35; }
        public static class VERSION_CODES {
            public static final int P = 28, Q = 29, R = 30, S = 31;
        }
    """,
    "android.os.Looper": "public static Looper getMainLooper() { return new Looper(); }",
    "android.os.Handler": """
        public Handler(Looper looper) {}
        public static boolean deferNextPost;
        private static Runnable posted;
        public boolean post(Runnable r) {
            if (deferNextPost) { deferNextPost = false; posted = r; }
            else r.run();
            return true;
        }
        public static void tickPosted() {
            Runnable next = posted; posted = null;
            if (next != null) next.run();
        }
        private static Runnable pending;
        private static Runnable afPending;
        public boolean postDelayed(Runnable r, long delay) {
            if (delay == 100) pending = r;
            if (delay == 350) afPending = r;
            return true;
        }
        public void removeCallbacks(Runnable r) {
            if (pending == r) pending = null;
            if (afPending == r) afPending = null;
        }
        public static void tickAf() {
            Runnable next = afPending; afPending = null;
            if (next != null) next.run();
        }
        public static void tick() {
            Runnable next = pending;
            pending = null;
            if (next != null) next.run();
        }
    """,
    "android.os.HandlerThread": """
        extends Thread
        public static final java.util.concurrent.atomic.AtomicInteger startedCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static final java.util.concurrent.atomic.AtomicInteger quitCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static volatile String failStartName;
        private boolean quitting;
        private boolean started;
        public HandlerThread(String name) { super(name); }
        @Override public synchronized void start() {
            if (getName().equals(failStartName)) throw new RuntimeException("handler thread failed: " + getName());
            started = true;
            startedCount.incrementAndGet();
            super.start();
        }
        @Override public void run() {
            synchronized (this) {
                while (!quitting) {
                    try { wait(); }
                    catch (InterruptedException e) { break; }
                }
            }
        }
        public Looper getLooper() { return new Looper(); }
        public synchronized boolean quitSafely() {
            if (!started || quitting) return false;
            quitting = true;
            quitCount.incrementAndGet();
            notifyAll();
            return true;
        }
    """,
    "android.os.Process": "public static int myUid() { return 1000; }",
    "android.net.Credentials": """
        public int getUid() { return 1000; }
        public int getPid() { return 42; }
    """,
    "android.net.LocalSocketAddress": """
        public enum Namespace { FILESYSTEM, ABSTRACT }
        public final String name;
        public LocalSocketAddress(String name, Namespace ns) { this.name = name; }
    """,
    "android.net.LocalSocket": """
        implements java.io.Closeable
        public static final int SOCKET_STREAM = 2;
        public static volatile java.io.IOException failBind;
        public static volatile LocalSocket lastCreated;
        public static volatile String bindTag = "sock";
        public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        public volatile boolean closedOutsideAcceptThread;
        public volatile boolean shutdownCalled;
        public volatile boolean shutdownAfterClose;
        public volatile Thread ownerAcceptThread;
        public volatile Thread closingThread;
        public LocalSocket() {
            lastCreated = this;
            android.system.Os.track(this);
        }
        public LocalSocket(int type) {
            lastCreated = this;
            android.system.Os.track(this);
        }
        public void bind(LocalSocketAddress addr) throws java.io.IOException {
            if (failBind != null) throw failBind;
            java.io.File f = new java.io.File(addr.name);
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
                out.write(bindTag.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
        }
        public java.io.FileDescriptor getFileDescriptor() { return fd; }
        public Credentials getPeerCredentials() throws java.io.IOException { return new Credentials(); }
        public void setSoTimeout(int ms) throws java.io.IOException {}
        public java.io.InputStream getInputStream() throws java.io.IOException {
            return new java.io.ByteArrayInputStream(new byte[0]);
        }
        public java.io.OutputStream getOutputStream() throws java.io.IOException {
            return new java.io.ByteArrayOutputStream();
        }
        public boolean inputShutdown;
        public void shutdownInput() throws java.io.IOException { inputShutdown = true; }
        public void shutdownOutput() throws java.io.IOException {}
        public void close() throws java.io.IOException {
            closingThread = Thread.currentThread();
            if (ownerAcceptThread != null && Thread.currentThread() != ownerAcceptThread) {
                closedOutsideAcceptThread = true;
            }
            ++closeCount;
            closedLatch.countDown();
        }
    """,
    "android.net.LocalServerSocket": """
        public static volatile java.io.IOException failConstruct;
        public static volatile java.io.IOException spontaneousAcceptError;
        public static volatile int transientAcceptErrors;
        public static volatile LocalSocket queuedPeer;
        public static final java.util.Map<java.io.FileDescriptor, LocalServerSocket> byFd =
                new java.util.concurrent.ConcurrentHashMap<>();
        public static volatile LocalServerSocket lastCreated;
        public final java.io.FileDescriptor fd;
        public final java.util.concurrent.CountDownLatch inAccept =
                new java.util.concurrent.CountDownLatch(1);
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int acceptCalls;
        public volatile int closeCount;
        public volatile boolean closedOutsideAcceptThread;
        public volatile Thread acceptThread;
        private boolean woken;
        public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {
            if (failConstruct != null) throw failConstruct;
            this.fd = fd;
            byFd.put(fd, this);
            lastCreated = this;
        }
        public void wake() {
            synchronized (this) {
                woken = true;
                notifyAll();
            }
        }
        public synchronized void enqueue(LocalSocket peer) {
            queuedPeer = peer;
            notifyAll();
        }
        public LocalSocket accept() throws java.io.IOException {
            ++acceptCalls;
            acceptThread = Thread.currentThread();
            LocalSocket sock = android.system.Os.socketFor(fd);
            if (sock != null) sock.ownerAcceptThread = acceptThread;
            inAccept.countDown();
            if (transientAcceptErrors > 0) {
                --transientAcceptErrors;
                throw new java.io.IOException("transient EMFILE");
            }
            if (spontaneousAcceptError != null) throw spontaneousAcceptError;
            synchronized (this) {
                while (!woken && queuedPeer == null) {
                    try { wait(); }
                    catch (InterruptedException e) { throw new java.io.IOException("interrupted", e); }
                }
                if (!woken && queuedPeer != null) {
                    LocalSocket next = queuedPeer;
                    queuedPeer = null;
                    return next;
                }
            }
            throw new java.io.IOException("shutdown");
        }
        public void close() throws java.io.IOException {
            if (acceptThread != null && Thread.currentThread() != acceptThread) {
                closedOutsideAcceptThread = true;
            }
            ++closeCount;
            byFd.remove(fd, this);
            closedLatch.countDown();
        }
    """,
    "android.system.OsConstants": "public static final int SHUT_RDWR = 2;",
    "android.system.ErrnoException": "extends Exception",
    "android.system.Os": """
        public static final java.util.Map<java.io.FileDescriptor, android.net.LocalSocket> sockets =
                new java.util.concurrent.ConcurrentHashMap<>();
        public static final java.util.concurrent.atomic.AtomicInteger shutdownCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static volatile boolean shutdownOnClosedFd;
        public static android.net.LocalSocket socketFor(java.io.FileDescriptor fd) {
            return sockets.get(fd);
        }
        public static void track(android.net.LocalSocket s) { sockets.put(s.fd, s); }
        public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {
            if (how != OsConstants.SHUT_RDWR) throw new AssertionError("unexpected how=" + how);
            shutdownCount.incrementAndGet();
            android.net.LocalSocket s = sockets.get(fd);
            if (s != null) {
                s.shutdownCalled = true;
                if (s.closeCount > 0) {
                    s.shutdownAfterClose = true;
                    shutdownOnClosedFd = true;
                }
            }
            android.net.LocalServerSocket srv = android.net.LocalServerSocket.byFd.get(fd);
            if (srv != null) srv.wake();
        }
    """,
    "android.os.SystemClock": """
        public static long elapsedRealtime() { return System.nanoTime() / 1000000; }
    """,
    "android.hardware.camera2.CameraAccessException": "extends Exception",
    "android.hardware.camera2.CameraCharacteristics": """
        public static final class Key<T> {}
        public static final int LENS_FACING_FRONT = 0, LENS_FACING_BACK = 1;
        public static final int LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED = 0;
        public static final int REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE = 6;
        public static final Key<Integer> LENS_FACING = new Key<>();
        public static final Key<Integer> SENSOR_ORIENTATION = new Key<>();
        public static final Key<Boolean> FLASH_INFO_AVAILABLE = new Key<>();
        public static final Key<Float> LENS_INFO_MINIMUM_FOCUS_DISTANCE = new Key<>();
        public static final Key<Integer> LENS_INFO_FOCUS_DISTANCE_CALIBRATION = new Key<>();
        public static final Key<float[]> LENS_INFO_AVAILABLE_APERTURES = new Key<>();
        public static final Key<float[]> LENS_INFO_AVAILABLE_FOCAL_LENGTHS = new Key<>();
        public static final Key<int[]> LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION = new Key<>();
        public static final Key<int[]> CONTROL_AE_AVAILABLE_MODES = new Key<>();
        public static final Key<int[]> CONTROL_AF_AVAILABLE_MODES = new Key<>();
        public static final Key<int[]> CONTROL_AWB_AVAILABLE_MODES = new Key<>();
        public static final Key<int[]> EDGE_AVAILABLE_EDGE_MODES = new Key<>();
        public static final Key<int[]> NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES = new Key<>();
        public static final Key<int[]> REQUEST_AVAILABLE_CAPABILITIES = new Key<>();
        public static final Key<int[]> SCALER_AVAILABLE_ROTATE_AND_CROP_MODES = new Key<>();
        public static final Key<Integer> CONTROL_MAX_REGIONS_AE = new Key<>();
        public static final Key<Integer> CONTROL_MAX_REGIONS_AF = new Key<>();
        public static final Key<android.util.Range<Integer>> CONTROL_AE_COMPENSATION_RANGE = new Key<>();
        public static final Key<android.util.Rational> CONTROL_AE_COMPENSATION_STEP = new Key<>();
        public static final Key<android.util.Range<Integer>[]> CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES = new Key<>();
        public static final Key<android.util.Range<Float>> CONTROL_ZOOM_RATIO_RANGE = new Key<>();
        public static final Key<android.graphics.Rect> SENSOR_INFO_ACTIVE_ARRAY_SIZE = new Key<>();
        public static final Key<android.util.SizeF> SENSOR_INFO_PHYSICAL_SIZE = new Key<>();
        public static final Key<android.hardware.camera2.params.StreamConfigurationMap>
                SCALER_STREAM_CONFIGURATION_MAP = new Key<>();
        public <T> T get(Key<T> key) { return null; }
        public java.util.Set<String> getPhysicalCameraIds() { return java.util.Collections.emptySet(); }
    """,
    "android.hardware.camera2.params.StreamConfigurationMap": """
        public android.util.Size[] getOutputSizes(int format) { return null; }
        public long getOutputMinFrameDuration(int format, android.util.Size size) { return 0L; }
    """,
    "android.hardware.camera2.params.MeteringRectangle": """
        public static final int METERING_WEIGHT_MAX = 1000;
        public MeteringRectangle(int x, int y, int w, int h, int weight) {}
    """,
    "android.hardware.camera2.params.OutputConfiguration": """
        public OutputConfiguration(android.view.Surface surface) {}
        public void setPhysicalCameraId(String id) {}
    """,
    "android.hardware.camera2.CaptureRequest": """
        public static final class Key<T> {}
        public static final int CONTROL_AE_MODE_ON = 1, CONTROL_AE_MODE_ON_AUTO_FLASH = 2,
                CONTROL_AE_MODE_ON_ALWAYS_FLASH = 3;
        public static final int CONTROL_AE_PRECAPTURE_TRIGGER_IDLE = 0,
                CONTROL_AE_PRECAPTURE_TRIGGER_START = 1;
        public static final int CONTROL_AF_MODE_AUTO = 1, CONTROL_AF_MODE_CONTINUOUS_VIDEO = 3,
                CONTROL_AF_MODE_CONTINUOUS_PICTURE = 4;
        public static final int CONTROL_AF_TRIGGER_START = 1, CONTROL_AF_TRIGGER_CANCEL = 2;
        public static final int CONTROL_AWB_MODE_AUTO = 1;
        public static final int CONTROL_VIDEO_STABILIZATION_MODE_OFF = 0;
        public static final int EDGE_MODE_HIGH_QUALITY = 2;
        public static final int NOISE_REDUCTION_MODE_HIGH_QUALITY = 2;
        public static final int LENS_OPTICAL_STABILIZATION_MODE_ON = 1;
        public static final int SCALER_ROTATE_AND_CROP_NONE = 0, SCALER_ROTATE_AND_CROP_90 = 1,
                SCALER_ROTATE_AND_CROP_180 = 2, SCALER_ROTATE_AND_CROP_270 = 3;
        public static final Key<Integer> CONTROL_AE_MODE = new Key<>();
        public static final Key<Integer> CONTROL_AE_EXPOSURE_COMPENSATION = new Key<>();
        public static final Key<Integer> CONTROL_AE_PRECAPTURE_TRIGGER = new Key<>();
        public static final Key<android.hardware.camera2.params.MeteringRectangle[]> CONTROL_AE_REGIONS = new Key<>();
        public static final Key<android.util.Range<Integer>> CONTROL_AE_TARGET_FPS_RANGE = new Key<>();
        public static final Key<Integer> CONTROL_AF_MODE = new Key<>();
        public static final Key<android.hardware.camera2.params.MeteringRectangle[]> CONTROL_AF_REGIONS = new Key<>();
        public static final Key<Integer> CONTROL_AF_TRIGGER = new Key<>();
        public static final Key<Integer> CONTROL_AWB_MODE = new Key<>();
        public static final Key<Integer> CONTROL_VIDEO_STABILIZATION_MODE = new Key<>();
        public static final Key<Float> CONTROL_ZOOM_RATIO = new Key<>();
        public static final Key<Integer> EDGE_MODE = new Key<>();
        public static final Key<Integer> FLASH_MODE = new Key<>();
        public static final Key<Integer> JPEG_ORIENTATION = new Key<>();
        public static final Key<Byte> JPEG_QUALITY = new Key<>();
        public static final Key<Integer> LENS_OPTICAL_STABILIZATION_MODE = new Key<>();
        public static final Key<Integer> NOISE_REDUCTION_MODE = new Key<>();
        public static final Key<Integer> SCALER_ROTATE_AND_CROP = new Key<>();
        public int flash, aeMode, template;
        public final java.util.List<android.view.Surface> targets = new java.util.ArrayList<>();
        public static class Builder {
            private final CaptureRequest request = new CaptureRequest();
            public Builder() {}
            public Builder(int template) { request.template = template; }
            public void addTarget(android.view.Surface s) { request.targets.add(s); }
            public <T> void set(Key<T> k, T v) {
                if (k == FLASH_MODE) request.flash = (Integer)v;
                if (k == CONTROL_AE_MODE) request.aeMode = (Integer)v;
            }
            public CaptureRequest build() { return request; }
        }
    """,
    "android.hardware.camera2.CaptureResult": """
        public static final class Key<T> {}
        public static final int CONTROL_AE_STATE_INACTIVE = 0, CONTROL_AE_STATE_CONVERGED = 2,
                CONTROL_AE_STATE_LOCKED = 3, CONTROL_AE_STATE_FLASH_REQUIRED = 4;
        public static final int CONTROL_AF_STATE_INACTIVE = 0, CONTROL_AF_STATE_PASSIVE_SCAN = 1,
                CONTROL_AF_STATE_PASSIVE_FOCUSED = 2, CONTROL_AF_STATE_ACTIVE_SCAN = 3,
                CONTROL_AF_STATE_FOCUSED_LOCKED = 4;
        public static final Key<Integer> CONTROL_AE_STATE = new Key<>();
        public static final Key<Integer> CONTROL_AF_MODE = new Key<>();
        public static final Key<Integer> CONTROL_AF_STATE = new Key<>();
        public static final Key<Float> CONTROL_ZOOM_RATIO = new Key<>();
        public static final Key<Float> LENS_APERTURE = new Key<>();
        public static final Key<Float> LENS_FOCAL_LENGTH = new Key<>();
        public static final Key<Float> LENS_FOCUS_DISTANCE = new Key<>();
        public static final Key<String> LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID = new Key<>();
        public static final Key<android.graphics.Rect> SCALER_CROP_REGION = new Key<>();
        public static final Key<Long> SENSOR_EXPOSURE_TIME = new Key<>();
        public static final Key<Integer> SENSOR_SENSITIVITY = new Key<>();
        public <T> T get(Key<T> key) { return null; }
        public long getFrameNumber() { return 0; }
    """,
    "android.hardware.camera2.TotalCaptureResult": """
        extends CaptureResult
        public java.util.Map<String, CaptureResult> getPhysicalCameraResults() {
            return java.util.Collections.emptyMap();
        }
    """,
    "android.hardware.camera2.CaptureFailure": "",
    "android.hardware.camera2.CameraDevice": """
        public static final int TEMPLATE_PREVIEW = 1, TEMPLATE_STILL_CAPTURE = 2;
        public static abstract class StateCallback {
            public static final int ERROR_CAMERA_DEVICE = 4, ERROR_CAMERA_SERVICE = 5;
            public abstract void onOpened(CameraDevice camera);
            public abstract void onDisconnected(CameraDevice camera);
            public abstract void onError(CameraDevice camera, int error);
        }
        public String getId() { return "0"; }
        public CaptureRequest.Builder createCaptureRequest(int template) throws CameraAccessException {
            return new CaptureRequest.Builder();
        }
        public void createCaptureSession(java.util.List<android.view.Surface> outputs,
                CameraCaptureSession.StateCallback cb, android.os.Handler h) throws CameraAccessException {}
        public void createCaptureSessionByOutputConfigurations(
                java.util.List<android.hardware.camera2.params.OutputConfiguration> outputs,
                CameraCaptureSession.StateCallback cb, android.os.Handler h) throws CameraAccessException {}
        public void close() {}
    """,
    "android.hardware.camera2.CameraCaptureSession": """
        public static abstract class CaptureCallback {
            public void onCaptureStarted(CameraCaptureSession s, CaptureRequest r, long ts, long frame) {}
            public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult res) {}
            public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {}
            public void onCaptureBufferLost(CameraCaptureSession s, CaptureRequest r,
                    android.view.Surface surface, long frame) {}
        }
        public static abstract class StateCallback {
            public abstract void onConfigured(CameraCaptureSession session);
            public abstract void onConfigureFailed(CameraCaptureSession session);
        }
        public int setRepeatingRequest(CaptureRequest r, CaptureCallback cb, android.os.Handler h)
                throws CameraAccessException { return 0; }
        public int capture(CaptureRequest r, CaptureCallback cb, android.os.Handler h)
                throws CameraAccessException { return 0; }
        public void close() {}
    """,
    "android.hardware.camera2.CameraManager": """
        public static abstract class AvailabilityCallback {
            public void onCameraAvailable(String id) {}
            public void onCameraAccessPrioritiesChanged() {}
        }
        public int registerCount;
        public int unregisterCount;
        public void registerAvailabilityCallback(AvailabilityCallback cb, android.os.Handler h) {
            ++registerCount;
        }
        public void unregisterAvailabilityCallback(AvailabilityCallback cb) {
            ++unregisterCount;
        }
        public String[] getCameraIdList() throws CameraAccessException { return new String[0]; }
        public CameraCharacteristics getCameraCharacteristics(String id) throws CameraAccessException {
            return new CameraCharacteristics();
        }
        public void openCamera(String id, CameraDevice.StateCallback cb, android.os.Handler h)
                throws CameraAccessException {}
    """,
    "org.json.JSONException": "extends Exception",
    "org.json.JSONObject": """
        public JSONObject put(String k, Object v) throws JSONException { return this; }
        public JSONObject put(String k, int v) throws JSONException { return this; }
        public JSONObject put(String k, double v) throws JSONException { return this; }
        public JSONObject put(String k, boolean v) throws JSONException { return this; }
    """,
    "dev.idroid.panel.Device": """
        static final Device PHONE = new Device();
        static Device current(android.content.Context c) { return PHONE; }
    """,
    "dev.idroid.panel.Kernel": """
        static java.io.File homeDir;
        static java.io.File home(android.content.Context c) { return homeDir; }
    """,
    "dev.idroid.panel.TorchLink": """
        interface CameraTorch { void set(boolean on); }
        static TorchLinkState state;
        static CameraTorch owner;
        static float guestLevel;
        static boolean guestConfirmed;
        static void publish() {
            if (lit() && guestLevel > 0) guestConfirmed = true;
            else if (!lit() && guestConfirmed) { guestLevel = 0; guestConfirmed = false; }
        }
        static void cameraOpening(String id, boolean hasFlash, CameraTorch t) {
            if (!hasFlash && !id.equals("1")) return;
            owner = t;
            state.beginCameraTakeover();
            publish();
        }
        static boolean cameraConfigured(String id, boolean hasFlash, CameraTorch t) {
            return owner == t && state.cameraConfigured();
        }
        static void cameraTorchSet(CameraTorch t, boolean on) {
            if (owner == t) { state.setCameraOn(on); publish(); }
        }
        static void cameraClosed(CameraTorch t) {
            if (owner == t) { owner = null; state.endCamera(); publish(); }
        }
        static boolean isCurrentCameraRequest(CameraTorch t, boolean on) {
            return owner == t && state.isCurrentCameraRequest(on);
        }
        static void request(boolean on) {
            guestLevel = on ? 1 : 0;
            guestConfirmed = false;
            state.onCameraTorchRequested(on);
            owner.set(on);
        }
        static boolean lit() {
            return (state.encodeStatus()[4] & TorchLinkState.FLAG_ON) != 0;
        }
    """,
    "dev.idroid.panel.VideoEncoderLink": """
        static final int MODE_CAMERA_AVC = 8, MODE_SCREEN_HEVC = 9, MODE_CARPLAY_AVC = 11;
        static int rate;
        static void serve(android.net.LocalSocket s, int mode, int fps) { rate = fps; }
    """,
    "dev.idroid.panel.CameraJpeg": """
        static byte[] decodeToNv12Frame(byte[] jpeg, int w, int h, int rot, long ts) {
            byte[] frame = new byte[9 + w * h * 3 / 2];
            frame[0] = 1;
            return frame;
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.app.Activity;
import android.hardware.camera2.*;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.ImageReader;
import android.os.Handler;
import android.util.Range;
import android.util.Size;
import android.util.SizeF;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.HandlerThread;
import android.system.Os;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

public class CameraLinkLifecycleTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    private static void resetStubs() {
        TorchLink.state = new TorchLinkState();
        TorchLink.state.configureHardware(true, 1);
        TorchLink.owner = null;
        TorchLink.guestLevel = 0;
        TorchLink.guestConfirmed = false;
        LocalSocket.failBind = null;
        LocalSocket.lastCreated = null;
        LocalServerSocket.failConstruct = null;
        LocalServerSocket.spontaneousAcceptError = null;
        LocalServerSocket.transientAcceptErrors = 0;
        LocalServerSocket.queuedPeer = null;
        LocalServerSocket.lastCreated = null;
        LocalServerSocket.byFd.clear();
        Os.sockets.clear();
        Os.shutdownCount.set(0);
        Os.shutdownOnClosedFd = false;
        HandlerThread.startedCount.set(0);
        HandlerThread.quitCount.set(0);
        HandlerThread.failStartName = null;
    }

    // Simulate a main camera with flash, a fast 2x and a 5x whose paired
    // YUV still output limits it to 30 fps. All three use the same wire sizes.
    static class Cameras extends CameraManager {
        CameraLink link;
        boolean jpeg, teleFlash, autoFlash, failSubmission, failPrecapture;
        boolean bound, boundOutput, missingPhysical, mismatchedRotation, failNextBaselineOpen;
        Integer afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED;
        long physicalExposure = 1000000L;
        int aeState = CaptureResult.CONTROL_AE_STATE_CONVERGED;
        long exposure = 1000000L;
        int previewFlash;
        LocalSocket peer;
        static class Shot {
            final CameraCaptureSession session;
            final CaptureRequest request;
            final CameraCaptureSession.CaptureCallback callback;
            final boolean bound;
            Shot(CameraCaptureSession session, CaptureRequest request,
                    CameraCaptureSession.CaptureCallback callback, boolean bound) {
                this.session = session; this.request = request; this.callback = callback;
                this.bound = bound;
            }
            void lose(android.view.Surface surface) {
                callback.onCaptureBufferLost(session, request, surface, 1);
            }
            void lose() { lose(request.targets.get(0)); }
        }
        final java.util.List<Shot> captures = new java.util.ArrayList<>();
        final java.util.List<Float> delivered = new java.util.ArrayList<>();
        String opened;
        CameraCaptureSession session;
        CameraCaptureSession.CaptureCallback preview;
        Runnable configure, beforePhysicalOpen, cameraError;
        final java.util.List<String> shots = new java.util.ArrayList<>();
        public String[] getCameraIdList() { return bound ? new String[]{"1"} : new String[]{"1", "2", "5"}; }
        public CameraCharacteristics getCameraCharacteristics(String id) {
            if (id.equals("5") && opened != null && beforePhysicalOpen != null) {
                Runnable action = beforePhysicalOpen; beforePhysicalOpen = null; action.run();
            }
            return new CameraCharacteristics() {
                public java.util.Set<String> getPhysicalCameraIds() {
                    return new java.util.HashSet<>(java.util.Arrays.asList("2", "5"));
                }
                @SuppressWarnings("unchecked") public <T> T get(Key<T> key) {
                    if (key == LENS_FACING) return (T)Integer.valueOf(LENS_FACING_BACK);
                    if (key == FLASH_INFO_AVAILABLE) return (T)Boolean.valueOf(id.equals("1") || teleFlash);
                    if (key == CONTROL_AE_AVAILABLE_MODES && autoFlash && id.equals("1"))
                        return (T)new int[]{CaptureRequest.CONTROL_AE_MODE_ON,
                                CaptureRequest.CONTROL_AE_MODE_ON_AUTO_FLASH};
                    if (key == CONTROL_AF_AVAILABLE_MODES) return (T)new int[]{CaptureRequest.CONTROL_AF_MODE_AUTO};
                    if (key == LENS_INFO_FOCUS_DISTANCE_CALIBRATION) return (T)Integer.valueOf(1);
                    if (key == SENSOR_ORIENTATION && mismatchedRotation) return (T)Integer.valueOf(180);
                    if (key == SCALER_AVAILABLE_ROTATE_AND_CROP_MODES && mismatchedRotation)
                        return id.equals("5") ? null : (T)new int[]{CaptureRequest.SCALER_ROTATE_AND_CROP_90};
                    if (key == LENS_INFO_MINIMUM_FOCUS_DISTANCE) return (T)Float.valueOf(id.equals("5") ? 2 : 8);
                    if (key == LENS_INFO_AVAILABLE_FOCAL_LENGTHS) return (T)new float[]{Float.parseFloat(id)};
                    if (key == SENSOR_INFO_PHYSICAL_SIZE) return (T)new SizeF(4, 3);
                    if (key == REQUEST_AVAILABLE_CAPABILITIES)
                        return (T)new int[]{REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE};
                    if (key == CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES) return (T)new Range[]{new Range<>(15, 60)};
                    if (key == SCALER_STREAM_CONFIGURATION_MAP) return (T)new StreamConfigurationMap() {
                        public Size[] getOutputSizes(int format) {
                            return format == android.graphics.ImageFormat.JPEG && !jpeg ? null
                                    : new Size[]{new Size(16, 16), new Size(2048, 1536)};
                        }
                        public long getOutputMinFrameDuration(int format, Size size) {
                            return id.equals("5") && size.getWidth() == 2048 ? 33333333 : 16666666;
                        }
                    };
                    return null;
                }
            };
        }
        public void openCamera(String id, CameraDevice.StateCallback cb, Handler handler)
                throws CameraAccessException {
            if (id.equals("1") && failNextBaselineOpen) {
                failNextBaselineOpen = false;
                throw new CameraAccessException();
            }
            opened = id;
            CameraDevice device = new CameraDevice() {
                public String getId() { return id; }
                public CaptureRequest.Builder createCaptureRequest(int template) {
                    return new CaptureRequest.Builder(template);
                }
                public void createCaptureSession(java.util.List<android.view.Surface> outputs,
                        CameraCaptureSession.StateCallback callback, Handler h) {
                    boundOutput = false;
                    session = new CameraCaptureSession() {
                        public int setRepeatingRequest(CaptureRequest r, CaptureCallback callback, Handler h) {
                            preview = callback;
                            previewFlash = r.flash;
                            return 0;
                        }
                        public int capture(CaptureRequest r, CaptureCallback callback, Handler h) {
                            if (r.template == CameraDevice.TEMPLATE_PREVIEW) {
                                if (failPrecapture) throw new IllegalStateException("AE rejected");
                                callback.onCaptureCompleted(this, r, new TotalCaptureResult() {
                                    @SuppressWarnings("unchecked") public <T> T get(Key<T> key) {
                                        return key == CONTROL_AE_STATE ? (T)Integer.valueOf(CONTROL_AE_STATE_CONVERGED) : null;
                                    }
                                });
                                return 0;
                            }
                            shots.add(id + "/" + r.flash);
                            captures.add(new Shot(this, r, callback, boundOutput));
                            if (failSubmission) throw new IllegalStateException("still rejected");
                            return 0;
                        }
                    };
                    configure = () -> callback.onConfigured(session);
                    if (!id.equals("5")) configure.run();
                }
                public void createCaptureSessionByOutputConfigurations(
                        java.util.List<android.hardware.camera2.params.OutputConfiguration> outputs,
                        CameraCaptureSession.StateCallback callback, Handler h) {
                    createCaptureSession(java.util.Collections.emptyList(), callback, h);
                    boundOutput = true;
                }
            };
            cameraError = () -> cb.onError(device, CameraDevice.StateCallback.ERROR_CAMERA_DEVICE);
            cb.onOpened(device);
        }
        void result(float ratio, float distance) {
            preview.onCaptureCompleted(session, null, new TotalCaptureResult() {
                @SuppressWarnings("unchecked") public <T> T get(Key<T> key) {
                    if (key == CONTROL_ZOOM_RATIO) return (T)Float.valueOf(ratio);
                    if (key == CONTROL_AE_STATE) return (T)Integer.valueOf(aeState);
                    if (key == SENSOR_EXPOSURE_TIME) return (T)Long.valueOf(exposure);
                    if (key == SENSOR_SENSITIVITY) return (T)Integer.valueOf(100);
                    if (key == CONTROL_AF_STATE) return (T)afState;
                    if (key == LENS_FOCUS_DISTANCE) return (T)Float.valueOf(distance);
                    return null;
                }
                public java.util.Map<String, CaptureResult> getPhysicalCameraResults() {
                    if (!bound || missingPhysical) return java.util.Collections.emptyMap();
                    CaptureResult frame = new CaptureResult() {
                        @SuppressWarnings("unchecked") public <T> T get(Key<T> key) {
                            if (key == CONTROL_ZOOM_RATIO) return (T)Float.valueOf(ratio);
                            if (key == CONTROL_AE_STATE) return (T)Integer.valueOf(aeState);
                            if (key == SENSOR_EXPOSURE_TIME) return (T)Long.valueOf(physicalExposure);
                            if (key == SENSOR_SENSITIVITY) return (T)Integer.valueOf(100);
                            if (key == CONTROL_AF_STATE) return (T)afState;
                            if (key == LENS_FOCUS_DISTANCE) return (T)Float.valueOf(distance);
                            return null;
                        }
                    };
                    return java.util.Collections.singletonMap("5", frame);
                }
            });
        }
        void validate() {
            result(1, 1);
            ImageReader.preview.emit();
        }
        void validateTele() {
            configure.run();
            validate();
        }
    }

    // Interleave real socket commands with deterministic Camera2 callbacks.
    private static void zoomStream(Cameras cameras, Object... steps) throws Exception {
        resetStubs();
        // Rear stream (5), optical zoom (7), then 5.0f in little endian.
        java.util.List<Object> script = new java.util.ArrayList<>(java.util.Arrays.asList(5, 7, 0, 0, 160, 64));
        script.addAll(java.util.Arrays.asList(steps));
        java.util.concurrent.CountDownLatch finished = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch ready = new java.util.concurrent.CountDownLatch(1);
        Activity activity = new Activity() {
            public int checkSelfPermission(String permission) { return 0; }
        };
        activity.cameraManager = cameras;
        LocalSocket peer = new LocalSocket() {
            final java.io.OutputStream output = new java.io.OutputStream() {
                float nativeZoom;
                public void write(int b) { throw new AssertionError("unexpected byte"); }
                public void write(byte[] packet) {
                    if (packet.length == 5 && packet[0] == 3)
                        nativeZoom = java.nio.ByteBuffer.wrap(packet).order(java.nio.ByteOrder.LITTLE_ENDIAN).getFloat(1);
                    if (packet.length > 16 && packet[0] == 1) cameras.delivered.add(nativeZoom);
                }
            };
            public java.io.OutputStream getOutputStream() { return output; }
            public java.io.InputStream getInputStream() {
                return new java.io.InputStream() {
                    int i;
                    public int read() {
                        if (i == 0) {
                            try { check(ready.await(2, TimeUnit.SECONDS), "link not ready"); }
                            catch (InterruptedException e) { throw new AssertionError(e); }
                        }
                        while (i < script.size()) {
                            Object step = script.get(i++);
                            if (step instanceof Integer) return (Integer)step;
                            ((Runnable)step).run();
                        }
                        finished.countDown();
                        return -1;
                    }
                };
            }
        };
        LocalServerSocket.queuedPeer = peer;
        cameras.peer = peer;
        try (CameraLink link = new CameraLink(activity)) {
            cameras.link = link;
            ready.countDown();
            check(peer.closedLatch.await(3, TimeUnit.SECONDS), "zoom stream did not finish");
            peer.closingThread.join(2000);
            check(!peer.closingThread.isAlive(), "camera peer did not finish cleanup");
            check(finished.getCount() == 0, "camera peer aborted before consuming the script");
        }
        LocalServerSocket listener = LocalServerSocket.lastCreated;
        check(listener.closedLatch.await(2, TimeUnit.SECONDS), "camera listener did not finish cleanup");
        listener.acceptThread.join(2000);
        check(!listener.acceptThread.isAlive(), "camera listener stayed alive");
    }

    // Open the encoder on a second socket before the delayed lens change runs.
    private static int encoderRate(int mode, int pid) {
        LocalSocket encoder = new LocalSocket() {
            public android.net.Credentials getPeerCredentials() {
                return new android.net.Credentials() { public int getPid() { return pid; } };
            }
            public java.io.InputStream getInputStream() {
                return new java.io.ByteArrayInputStream(new byte[]{(byte)mode});
            }
        };
        VideoEncoderLink.rate = 0;
        LocalServerSocket.lastCreated.enqueue(encoder);
        try { check(encoder.closedLatch.await(2, TimeUnit.SECONDS), "encoder not accepted"); }
        catch (InterruptedException e) { throw new AssertionError(e); }
        return VideoEncoderLink.rate;
    }

    private static void testShutterOrder() throws Exception {
        Runnable tick = Handler::tick;
        int still = CameraFlash.CMD_STILL_FLASH_OFF;
        Cameras wide = new Cameras();
        zoomStream(wide, tick, (Runnable)wide::validateTele,
                7, 0, 0, 128, 63, still, 7, 0, 0, 160, 64, tick, (Runnable)wide::validate, (Runnable)() -> ImageReader.still.emit());
        check(wide.shots.equals(java.util.Collections.singletonList("1/0"))
                && wide.delivered.equals(java.util.Collections.singletonList(1f)),
                "1x shutter between two 5x requests must use the main camera: " + wide.shots);

        Cameras opening = new Cameras();
        zoomStream(opening, tick, 7, 0, 0, 128, 63, still, (Runnable)opening::validateTele, tick, (Runnable)opening::validate);
        check(opening.shots.equals(java.util.Collections.singletonList("1/0")),
                "1x shutter on a reopening telephoto: " + opening.shots);

        for (boolean jpeg : new boolean[]{false, true}) {
            Cameras resumed = new Cameras();
            resumed.jpeg = jpeg;
            // Of two 2x submissions only the first gets an image before pause.
            // The old reader's late callback must not consume the retried shot.
            zoomStream(resumed, 7, 0, 0, 0, 64, tick, (Runnable)resumed::validate,
                    still, still, (Runnable)() -> {
                        ImageReader old = ImageReader.still;
                        old.emit();
                        resumed.link.pause();
                        resumed.link.resume();
                        resumed.validate();
                        old.emit();
                    }, 7, 0, 0, 128, 63, still, tick, (Runnable)() -> {
                        check("2".equals(resumed.opened), "retried 2x shutter must finish first");
                        ImageReader.still.emit();
                    }, tick, (Runnable)resumed::validate, (Runnable)() -> ImageReader.still.emit());
            check(resumed.shots.equals(java.util.Arrays.asList("2/0", "2/0", "2/0", "1/0")),
                    "retry only the unacquired shutter: " + resumed.shots);
            check(resumed.delivered.equals(java.util.Arrays.asList(2f, 2f, 1f)),
                    "wrong still sequence after resume: " + resumed.delivered);
        }
    }

    private static void testTorchAndEncoder() throws Exception {
        Runnable tick = Handler::tick;
        Cameras lit = new Cameras();
        zoomStream(lit, (Runnable)() -> TorchLink.request(true), tick, (Runnable)() -> {
            check("1".equals(lit.opened) && lit.previewFlash == 2 && TorchLink.lit(),
                    "retain the LED instead of opening a flashless lens");
            TorchLink.request(false);
        }, tick);
        check("5".equals(lit.opened), "turning the torch off permits telephoto again");

        Cameras dark = new Cameras();
        zoomStream(dark, tick, (Runnable)dark::validateTele, (Runnable)() -> {
            TorchLink.request(true);
            check(!TorchLink.lit() && dark.previewFlash == 0, "flashless lens acknowledged the LED");
        }, tick, (Runnable)() -> check("1".equals(dark.opened) && dark.previewFlash == 2 && TorchLink.lit(),
                "return to the LED owner for continuous torch"));

        Cameras capable = new Cameras();
        capable.teleFlash = true;
        zoomStream(capable, (Runnable)() -> TorchLink.request(true), tick, (Runnable)capable::validateTele,
                (Runnable)() -> check("5".equals(capable.opened) && capable.previewFlash == 2 && TorchLink.lit(),
                        "keep optical zoom on a torch-capable telephoto"),
                (Runnable)() -> check(TorchLink.guestLevel == 1, "guest torch readback survives the handoff"));

        Cameras cancelled = new Cameras();
        cancelled.teleFlash = true;
        zoomStream(cancelled, (Runnable)() -> TorchLink.request(true), tick, (Runnable)() -> {
            check(TorchLink.guestLevel == 1, "torch stays on while the new session configures");
            TorchLink.request(false);
        }, (Runnable)cancelled::validateTele, (Runnable)() ->
                check(!TorchLink.lit() && TorchLink.guestLevel == 0 && cancelled.previewFlash == 0,
                        "off during handoff must cancel the inherited torch"));

        Cameras stopped = new Cameras();
        stopped.teleFlash = true;
        zoomStream(stopped, (Runnable)() -> TorchLink.request(true), tick, (Runnable)() -> {
            stopped.link.pause();
            check(TorchLink.owner == null && !TorchLink.lit() && TorchLink.guestLevel == 0,
                    "pause during the handoff releases torch ownership and guest readback");
            stopped.configure.run();
            check(TorchLink.owner == null, "stale configuration cannot reclaim the torch");
        });

        Cameras pendingTorch = new Cameras();
        zoomStream(pendingTorch, (Runnable)() -> pendingTorch.beforePhysicalOpen = () -> {
            TorchLink.request(true);
            check(!TorchLink.lit(), "pending request is not yet confirmed by hardware");
        }, tick, (Runnable)() -> check(!TorchLink.lit() && TorchLink.guestLevel == 1,
                "opening a flashless lens must retain intent without publishing ON"),
                (Runnable)pendingTorch::validateTele, tick, (Runnable)() ->
                    check("1".equals(pendingTorch.opened) && TorchLink.lit() && TorchLink.guestLevel == 1,
                            "fallback confirms the pending torch without losing the guest level"));

        Cameras slow = new Cameras();
        zoomStream(slow, tick, (Runnable)slow::validateTele,
                (Runnable)() -> check(encoderRate(8, 42) == 30, "default encoder rate"),
                CameraFlash.CMD_TARGET_FPS, 15, 60, (Runnable)() -> {
                    check("5".equals(slow.opened), "test must precede the lens transition");
                    check(encoderRate(8, 42) == 60, "encoder must use the validated 60 fps fallback");
                    check(encoderRate(8, 43) == 30 && encoderRate(9, 42) == 30, "unrelated encoder rate");
                }, tick, CameraFlash.CMD_TARGET_FPS, 15, 30,
                (Runnable)() -> check(encoderRate(8, 42) == 30, "explicit 30 fps encoder rate"));
    }

    private static void testLensValidation() throws Exception {
        for (boolean timeout : new boolean[]{false, true}) {
            Cameras focusing = new Cameras();
            focusing.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN;
            zoomStream(focusing, (Runnable)Handler::tick, CameraFlash.CMD_STILL_FLASH_OFF,
                    (Runnable)focusing::validateTele, (Runnable)() -> {
                        check(focusing.shots.isEmpty(), "validated lens must finish AF before the shutter");
                        if (timeout) Handler.tickAf();
                        else {
                            focusing.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED;
                            focusing.result(1, 1);
                        }
                        check(focusing.shots.equals(java.util.Collections.singletonList("5/0")),
                                "focus completion or timeout releases the queued shutter");
                    });
        }
        for (boolean timeout : new boolean[]{false, true}) {
            Cameras mainFocus = new Cameras();
            zoomStream(mainFocus, (Runnable)Handler::tick, (Runnable)mainFocus::validateTele,
                    7, 0, 0, 128, 63, CameraFlash.CMD_STILL_FLASH_OFF, (Runnable)Handler::tick,
                    (Runnable)() -> {
                        check(mainFocus.shots.isEmpty(), "main shutter waits for its first preview result");
                        mainFocus.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN;
                        mainFocus.validate();
                        check(mainFocus.shots.isEmpty(), "new main lens must finish autofocus");
                        if (timeout) Handler.tickAf();
                        else {
                            mainFocus.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED;
                            mainFocus.result(1, 1);
                        }
                        check(mainFocus.shots.equals(java.util.Collections.singletonList("1/0")),
                                "focused or timed-out main shutter is released");
                    });
        }
        for (boolean timeout : new boolean[]{false, true}) {
            Cameras interrupted = new Cameras();
            zoomStream(interrupted, (Runnable)Handler::tick, (Runnable)interrupted::validateTele,
                    (Runnable)() -> interrupted.failNextBaselineOpen = true,
                    7, 0, 0, 128, 63, CameraFlash.CMD_STILL_FLASH_OFF, (Runnable)Handler::tick,
                    (Runnable)() -> {
                        check(interrupted.shots.isEmpty(), "failed zoom-out must retain the shutter");
                        interrupted.link.resume();
                        check("1".equals(interrupted.opened), "recovery reopens the main camera");
                        check(interrupted.shots.isEmpty(), "recovered main shutter still waits for validation");
                        ImageReader.preview.emit();
                        check(interrupted.shots.isEmpty(), "an image without a result cannot validate recovery");
                        interrupted.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN;
                        interrupted.result(1, 1);
                        check(interrupted.shots.isEmpty(), "a result alone cannot validate recovery");
                        ImageReader.preview.emit();
                        check(interrupted.shots.isEmpty(), "validated recovered lens must finish autofocus");
                        if (timeout) Handler.tickAf();
                        else {
                            interrupted.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED;
                            interrupted.result(1, 1);
                        }
                        check(interrupted.shots.equals(java.util.Collections.singletonList("1/0")),
                                "recovered main shutter waits for focus completion or its timeout");
                    });
        }
        for (boolean timeout : new boolean[]{false, true}) {
            Cameras pausedFallback = new Cameras();
            zoomStream(pausedFallback, (Runnable)Handler::tick, (Runnable)pausedFallback::validateTele,
                    (Runnable)() -> {
                        pausedFallback.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN;
                        pausedFallback.result(1, 1);
                    }, CameraFlash.CMD_STILL_FLASH_OFF, (Runnable)() -> {
                        check(pausedFallback.shots.isEmpty(), "telephoto shutter waits for autofocus");
                        // Camera2 posts the fallback open after releasing the validated telephoto.
                        // Let the activity pause before that queued open can mark validation pending.
                        Handler.deferNextPost = true;
                        pausedFallback.cameraError.run();
                        pausedFallback.link.pause();
                        Handler.tickPosted();
                        pausedFallback.link.resume();
                        check("1".equals(pausedFallback.opened), "paused fallback reopens the baseline");
                        check(pausedFallback.shots.isEmpty(), "paused fallback must still await baseline validation");
                        ImageReader.preview.emit();
                        check(pausedFallback.shots.isEmpty(), "fallback image needs a capture result");
                        pausedFallback.validate();
                        check(pausedFallback.shots.isEmpty(), "validated fallback must still await autofocus");
                        if (timeout) Handler.tickAf();
                        else {
                            pausedFallback.afState = CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED;
                            pausedFallback.result(1, 1);
                        }
                        check(pausedFallback.shots.equals(java.util.Collections.singletonList("1/0")),
                                "paused fallback shutter waits for focus completion or its timeout");
                    });
        }
        Cameras rotated = new Cameras();
        rotated.mismatchedRotation = true;
        zoomStream(rotated, (Runnable)Handler::tick, (Runnable)Handler::tick,
                (Runnable)() -> check("2".equals(rotated.opened),
                        "skip a lens that changes the wire rotation-swap decision"));
    }

    private static void testSwitches() throws Exception {
        Runnable tick = Handler::tick;
        int still = CameraFlash.CMD_STILL_FLASH_OFF, fpsCommand = CameraFlash.CMD_TARGET_FPS;
        Cameras rejected = new Cameras();
        zoomStream(rejected, tick, still, (Runnable)() -> rejected.configure.run(),
                still, (Runnable)() -> rejected.result(1.5f, 1), (Runnable)rejected::validate,
                (Runnable)() -> ImageReader.still.emit());
        check(rejected.shots.equals(java.util.Arrays.asList("1/0", "1/0")),
                "both shutters must wait for fallback: " + rejected.shots);

        Cameras remaining = new Cameras();
        zoomStream(remaining, tick, (Runnable)() -> {
            remaining.configure.run();
            remaining.result(1.5f, 1);
        }, tick);
        check("2".equals(remaining.opened), "retry shorter stop at unchanged zoom");

        Cameras near = new Cameras();
        zoomStream(near, (Runnable)() -> near.result(1, 4), tick, tick);
        check("2".equals(near.opened), "close focus survives the intermediate reopen");
        Cameras far = new Cameras();
        zoomStream(far, (Runnable)() -> far.result(1, 4), tick, tick, (Runnable)() -> far.result(1, 1), tick);
        check("5".equals(far.opened), "calibrated 2x result can release close focus");

        Cameras fps = new Cameras();
        zoomStream(fps, fpsCommand, 15, 60, tick);
        check("2".equals(fps.opened), "paired YUV duration excludes 5x at 60 fps");
        Cameras slower = new Cameras();
        zoomStream(slower, fpsCommand, 15, 60, tick, fpsCommand, 15, 30, tick);
        check("5".equals(slower.opened), "30 fps restores 5x without moving the slider");
        Cameras faster = new Cameras();
        zoomStream(faster, tick, (Runnable)() -> faster.configure.run(), tick, fpsCommand, 15, 60, tick);
        check("2".equals(faster.opened), "60 fps moves off a slow live camera");

        Cameras flash = new Cameras();
        zoomStream(flash, tick, CameraFlash.CMD_STILL_FLASH_ON, (Runnable)() -> flash.configure.run(), tick, (Runnable)flash::validate);
        check(flash.shots.equals(java.util.Collections.singletonList("1/1")),
                "forced flash needs the main camera: " + flash.shots);
    }

    private static void testLostStillAndRetries() throws Exception {
        Runnable tick = Handler::tick;
        int still = CameraFlash.CMD_STILL_FLASH_OFF;
        for (boolean jpeg : new boolean[]{false, true}) {
            Cameras lost = new Cameras();
            lost.jpeg = jpeg;
            zoomStream(lost, 7, 0, 0, 0, 64, tick, (Runnable)lost::validate,
                    still, still, 7, 0, 0, 128, 63, still, tick, (Runnable)() -> {
                        check(lost.shots.size() == 1, "only one still may await acquisition");
                        Cameras.Shot first = lost.captures.get(0);
                        first.lose(new android.view.Surface());
                        first.callback.onCaptureCompleted(first.session, first.request, new TotalCaptureResult());
                        check("2".equals(lost.opened) && lost.shots.size() == 1,
                                "metadata and another target's loss must not release the still");
                        first.lose();
                        lost.link.resume();
                        lost.validate();
                        first.lose(); // Late callbacks cannot retry the replacement reader.
                        check(lost.shots.size() == 2, "retry the lost shutter exactly once");
                        ImageReader.still.emit();
                        ImageReader.still.emit();
                    }, tick, (Runnable)lost::validate, (Runnable)() -> ImageReader.still.emit());
            check(lost.shots.equals(java.util.Arrays.asList("2/0", "2/0", "2/0", "1/0")),
                    "lost still retry must precede newer shutters: " + lost.shots);
            check(lost.delivered.equals(java.util.Arrays.asList(2f, 2f, 1f)),
                    "lost still displaced guest framing: " + lost.delivered);
        }

        Cameras persistent = new Cameras();
        persistent.failSubmission = true;
        zoomStream(persistent, 7, 0, 0, 0, 64, tick, (Runnable)persistent::validate,
                still, still, (Runnable)() -> {
                    persistent.link.resume();
                    persistent.validate(); // Preview success cannot replenish this shot's budget.
                    check(persistent.peer.inputShutdown && persistent.shots.size() == 2,
                            "permanently rejected still must close the guest FIFO after one retry");
                });

        Cameras twiceLost = new Cameras();
        zoomStream(twiceLost, 7, 0, 0, 0, 64, tick, (Runnable)twiceLost::validate,
                still, (Runnable)() -> {
                    twiceLost.captures.get(0).lose();
                    twiceLost.link.resume();
                    twiceLost.validate();
                    twiceLost.captures.get(1).lose();
                    check(twiceLost.peer.inputShutdown && twiceLost.shots.size() == 2,
                            "repeated buffer loss must use the same retry budget");
                });

        Cameras independent = new Cameras();
        zoomStream(independent, 7, 0, 0, 0, 64, tick, (Runnable)independent::validate,
                still, still, (Runnable)() -> {
                    independent.captures.get(0).lose();
                    independent.link.resume(); independent.validate();
                    ImageReader.still.emit();
                    independent.captures.get(2).lose();
                    independent.link.resume(); independent.validate();
                    ImageReader.still.emit();
                    check(!independent.peer.inputShutdown, "new shutter needs an independent retry budget");
                });
        check(independent.delivered.equals(java.util.Arrays.asList(2f, 2f)),
                "independent lost shutters must each deliver once");

        Cameras ae = new Cameras();
        ae.autoFlash = ae.failPrecapture = true;
        zoomStream(ae, tick, (Runnable)ae::validateTele,
                CameraFlash.CMD_STILL_FLASH_AUTO, tick, (Runnable)ae::validate, (Runnable)() -> {
                    ae.link.resume();
                    check(ae.peer.inputShutdown && ae.shots.isEmpty(),
                            "rejected AE precapture must also have a bounded shutter budget");
                });
    }

    private static void testAutomaticFlash() throws Exception {
        Runnable tick = Handler::tick;
        for (int scene : new int[]{0, 1, 2}) {
            Cameras cameras = new Cameras();
            cameras.autoFlash = true;
            if (scene == 0) cameras.exposure = 1000000000L;
            if (scene == 2) cameras.aeState = CaptureResult.CONTROL_AE_STATE_INACTIVE;
            zoomStream(cameras, CameraFlash.CMD_ENABLE_SCENE_META, tick,
                    (Runnable)cameras::validateTele, CameraFlash.CMD_STILL_FLASH_AUTO,
                    tick, (Runnable)cameras::validate, (Runnable)() -> {
                        check(cameras.captures.size() == 1, "auto flash must submit one still");
                        Cameras.Shot shot = cameras.captures.get(0);
                        boolean bright = cameras.exposure == 1000000L
                                && cameras.aeState == CaptureResult.CONTROL_AE_STATE_CONVERGED;
                        check((bright ? "5" : "1").equals(cameras.opened),
                                "auto flash must keep only a confirmed bright telephoto");
                        check(shot.request.aeMode == (bright ? 0 : CaptureRequest.CONTROL_AE_MODE_ON_AUTO_FLASH),
                                "dark/unsettled fallback must meter with auto flash: " + shot.request.aeMode);
                    });
        }
        // The logical camera can remain bright while its bound telephoto is dark,
        // or the reverse. A missing physical result invalidates a prior bright one.
        for (int scene : new int[]{0, 1, 2}) {
            Cameras cameras = new Cameras();
            cameras.bound = cameras.autoFlash = true;
            cameras.exposure = scene == 1 ? 1000000000L : 1000000L;
            cameras.physicalExposure = scene == 0 ? 1000000000L : 1000000L;
            final int selectedScene = scene;
            zoomStream(cameras, CameraFlash.CMD_ENABLE_SCENE_META, tick,
                    (Runnable)cameras::validate, (Runnable)() -> {
                        if (selectedScene == 2) {
                            cameras.missingPhysical = true;
                            cameras.result(1, 1);
                        }
                    }, CameraFlash.CMD_STILL_FLASH_AUTO, tick, (Runnable)cameras::validate, (Runnable)() -> {
                        check(cameras.captures.size() == 1, "bound-output auto shutter did not finish");
                        check(cameras.captures.get(0).bound == (selectedScene == 1),
                                "auto flash used another sensor's exposure or retained stale metadata");
                    });
        }
        for (boolean zoomOut : new boolean[]{false, true}) {
            for (Integer af : new Integer[]{CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN, null}) {
                Cameras cameras = new Cameras();
                cameras.autoFlash = true;
                cameras.aeState = CaptureResult.CONTROL_AE_STATE_INACTIVE;
                cameras.afState = af;
                zoomStream(cameras, CameraFlash.CMD_ENABLE_SCENE_META, tick,
                        (Runnable)cameras::validateTele, CameraFlash.CMD_STILL_FLASH_AUTO,
                        (Runnable)() -> {
                            cameras.aeState = CaptureResult.CONTROL_AE_STATE_CONVERGED;
                            cameras.result(1, 1);
                        }, 7, 0, 0, zoomOut ? 128 : 160, zoomOut ? 63 : 64, tick, (Runnable)() -> {
                            if (af != null) check(cameras.captures.isEmpty(), "AF wait was bypassed");
                            Handler.tickAf();
                            check(cameras.captures.size() == 1 && "5".equals(cameras.opened),
                                    "newly bright lens must resume the deferred shutter with bounded AF");
                            ImageReader.still.emit();
                        }, tick);
                check((zoomOut ? "1" : "5").equals(cameras.opened),
                        "finish the shutter before applying a newer zoom-out");
                check(cameras.delivered.equals(java.util.Collections.singletonList(5f)),
                        "deferred shutter must retain its telephoto framing");
            }
        }
    }

    public static void main(String[] args) throws Exception {
        File home = new File(args[0]);
        Kernel.homeDir = home;
        File sockFile = new File(home, "camera.sock");
        testLensValidation();
        testSwitches();
        testShutterOrder();
        testTorchAndEncoder();
        testLostStillAndRetries();
        testAutomaticFlash();

        // 1. close() wakes blocked accept() via SHUT_RDWR, closes listener/bound only on
        //    camera-link thread, does not unlink camera.sock, and is idempotent.
        resetStubs();
        Activity a1 = new Activity();
        LocalSocket.bindTag = "first";
        CameraLink link1 = new CameraLink(a1);
        LocalSocket sock1 = LocalSocket.lastCreated;
        LocalServerSocket srv1 = LocalServerSocket.lastCreated;
        check(srv1.inAccept.await(2, TimeUnit.SECONDS), "link1 entered accept()");
        check(sockFile.exists(), "camera.sock exists after bind");

        link1.close();
        check(srv1.closedLatch.await(2, TimeUnit.SECONDS), "srv1 closed on camera-link thread");
        check(sock1.closedLatch.await(2, TimeUnit.SECONDS), "sock1 closed on camera-link thread");
        srv1.acceptThread.join(2000);
        check(!srv1.acceptThread.isAlive(), "camera-link thread exited after close()");
        check(Os.shutdownCount.get() == 1 && sock1.shutdownCalled, "close() called Os.shutdown(SHUT_RDWR) once");
        check(!sock1.shutdownAfterClose && !Os.shutdownOnClosedFd, "shutdown happened before close");
        check(srv1.closeCount == 1 && sock1.closeCount == 1, "listener and bound each closed once");
        check(!srv1.closedOutsideAcceptThread && !sock1.closedOutsideAcceptThread,
                "listener and bound closed only on accept thread");
        check(sockFile.exists(), "close() must not unlink camera.sock");
        check(a1.cameraManager.registerCount == 1 && a1.cameraManager.unregisterCount == 1,
                "availability callback registered and unregistered once");

        // Second close() is a no-op.
        link1.close();
        check(Os.shutdownCount.get() == 1, "second close() did not call Os.shutdown again");
        check(a1.cameraManager.unregisterCount == 1, "second close() did not double-unregister");

        // 2. Activity recreation overlap: replacement link binds camera.sock before old.close().
        resetStubs();
        Activity oldAct = new Activity();
        Activity newAct = new Activity();
        LocalSocket.bindTag = "old-activity";
        CameraLink oldLink = new CameraLink(oldAct);
        LocalSocket oldSock = LocalSocket.lastCreated;
        LocalServerSocket oldSrv = LocalServerSocket.lastCreated;
        check(oldSrv.inAccept.await(2, TimeUnit.SECONDS), "oldLink entered accept()");

        LocalSocket.bindTag = "new-activity";
        CameraLink newLink = new CameraLink(newAct);
        LocalSocket newSock = LocalSocket.lastCreated;
        LocalServerSocket newSrv = LocalServerSocket.lastCreated;
        check(newSrv.inAccept.await(2, TimeUnit.SECONDS), "newLink entered accept()");

        oldLink.close();
        check(oldSrv.closedLatch.await(2, TimeUnit.SECONDS), "oldSrv closed");
        check(oldSock.closedLatch.await(2, TimeUnit.SECONDS), "oldSock closed");
        check(sockFile.exists(), "replacement camera.sock survived oldLink.close()");
        String content = new String(Files.readAllBytes(sockFile.toPath()), StandardCharsets.UTF_8);
        check("new-activity".equals(content), "camera.sock still belongs to replacement link: " + content);
        check(newSrv.acceptThread.isAlive() && newSock.closeCount == 0, "newLink remains active");

        newLink.close();
        check(newSrv.closedLatch.await(2, TimeUnit.SECONDS), "newSrv closed");
        check(newSock.closedLatch.await(2, TimeUnit.SECONDS), "newSock closed");
        newSrv.acceptThread.join(2000);
        check(!newSrv.acceptThread.isAlive(), "newLink thread exited");

        // 3a. One-shot transient accept() IOException retries after a bounded delay and
        //     continues accepting subsequent guest connections without spinning or closing.
        resetStubs();
        Activity a3a = new Activity();
        LocalSocket recoveredPeer = new LocalSocket();
        LocalServerSocket.transientAcceptErrors = 1;
        LocalServerSocket.queuedPeer = recoveredPeer;
        CameraLink link3a = new CameraLink(a3a);
        LocalSocket sock3a = LocalSocket.lastCreated;
        LocalServerSocket srv3a = LocalServerSocket.lastCreated;
        check(recoveredPeer.closedLatch.await(2, TimeUnit.SECONDS),
                "listener recovered after one-shot accept error and handled next peer");
        check(srv3a.acceptCalls >= 2 && srv3a.closeCount == 0 && sock3a.closeCount == 0,
                "listener stayed open after recovering from transient accept error");
        link3a.close();
        check(srv3a.closedLatch.await(2, TimeUnit.SECONDS), "recovered srv3a closed on close()");
        check(sock3a.closedLatch.await(2, TimeUnit.SECONDS), "recovered sock3a closed on close()");
        srv3a.acceptThread.join(2000);
        check(!srv3a.acceptThread.isAlive(), "recovered listener thread exited on close()");

        // 3b. Persistent accept() IOException stops after bounded retries (no spin loop),
        //     clears bound before closing, and later close() does not shutdown the closed fd.
        resetStubs();
        Activity a3 = new Activity();
        LocalServerSocket.spontaneousAcceptError = new IOException("persistent listener failure");
        CameraLink link3 = new CameraLink(a3);
        LocalSocket sock3 = LocalSocket.lastCreated;
        LocalServerSocket srv3 = LocalServerSocket.lastCreated;
        check(srv3.closedLatch.await(2, TimeUnit.SECONDS), "persistent error closed srv3");
        check(sock3.closedLatch.await(2, TimeUnit.SECONDS), "persistent error closed sock3");
        srv3.acceptThread.join(2000);
        check(!srv3.acceptThread.isAlive(), "camera-link thread exited without spinning");
        check(srv3.acceptCalls == 4, "accept() stopped after 1 + 3 bounded retries, got " + srv3.acceptCalls);
        check(srv3.closeCount == 1 && sock3.closeCount == 1, "both sockets closed once on persistent exit");
        check(!srv3.closedOutsideAcceptThread && !sock3.closedOutsideAcceptThread,
                "persistent exit closed sockets on accept thread");

        link3.close();
        check(Os.shutdownCount.get() == 0 && !Os.shutdownOnClosedFd,
                "close() after persistent exit must not call Os.shutdown on closed fd");

        // 4a. Constructor failure during bind() closes socket without leaking threads.
        resetStubs();
        Activity a4a = new Activity();
        LocalSocket.failBind = new IOException("bind failed");
        boolean threw = false;
        try {
            new CameraLink(a4a);
        } catch (IOException expected) {
            threw = true;
        }
        check(threw, "bind failure propagated IOException");
        check(LocalSocket.lastCreated.closeCount == 1, "bind failure closed bound socket");
        check(HandlerThread.startedCount.get() == 0 && a4a.cameraManager.registerCount == 0,
                "bind failure left no started threads or callbacks");

        // 4b. Constructor failure during LocalServerSocket creation closes bound socket.
        resetStubs();
        Activity a4b0 = new Activity();
        LocalServerSocket.failConstruct = new IOException("listen failed");
        threw = false;
        try {
            new CameraLink(a4b0);
        } catch (IOException expected) {
            threw = true;
        }
        check(threw, "LocalServerSocket failure propagated IOException");
        check(LocalSocket.lastCreated.closeCount == 1, "LocalServerSocket failure closed bound socket");
        check(HandlerThread.startedCount.get() == 0 && a4b0.cameraManager.registerCount == 0,
                "LocalServerSocket failure left no started threads or callbacks");

        // 4c. Constructor failure after registering availability callback cleans up callback,
        //     already-started HandlerThreads, server socket, and bound socket.
        resetStubs();
        Activity a4b = new Activity();
        HandlerThread.failStartName = "camera-jpeg";
        threw = false;
        try {
            new CameraLink(a4b);
        } catch (RuntimeException expected) {
            threw = true;
        }
        check(threw, "late constructor failure propagated RuntimeException");
        check(LocalServerSocket.lastCreated.closeCount == 1, "late failure closed server socket");
        check(LocalSocket.lastCreated.closeCount == 1, "late failure closed bound socket");
        check(a4b.cameraManager.registerCount == 1 && a4b.cameraManager.unregisterCount == 1,
                "late failure unregistered availability callback");
        check(HandlerThread.startedCount.get() == 2 && HandlerThread.quitCount.get() == 2,
                "late failure quit all started HandlerThreads");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    header = f"public class {cls}"
    if stripped.startswith("<"):
        generic, stripped = stripped.split("\n", 1)
        header = f"public class {cls}{generic.strip()}"
        stripped = stripped.strip()
    if stripped.startswith("extends ") or stripped.startswith("implements "):
        first, *rest = stripped.split("\n", 1)
        header = f"{header} {first.strip()}"
        stripped = rest[0].strip() if rest else ""
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\n{header} {{\n{stripped}\n}}\n", encoding="utf-8")


class CameraLinkLifecycleTest(unittest.TestCase):
    def test_listener_lifecycle(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/CameraLinkLifecycleTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.extend(str(PANEL / name) for name in PURE_SOURCES)
            comp = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", str(out), *java_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.CameraLinkLifecycleTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
