// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.OutputConfiguration;
import android.util.Range;
import android.util.Rational;
import android.hardware.camera2.*;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.display.DisplayManager;
import android.content.Context;
import android.view.Display;
import android.util.DisplayMetrics;
import android.util.Size;
import android.util.SizeF;
import android.media.Image;
import android.media.ImageReader;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.view.Surface;
import java.io.Closeable;
import java.io.DataInputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import org.json.JSONObject;
import org.json.JSONException;
import dev.idroid.panel.CameraSelection.Request;
import dev.idroid.panel.CameraSelection.Lens;

/** Foreground Android endpoint for the guest capture service's camera streams. */
final class CameraLink implements Closeable {
    static final String ENABLED = "iphone_camera_enabled";
    static final String HAS_WIDE = "camera_has_ultra_wide";
    static final String PREFER_WIDE = "iphone_prefer_ultra_wide";
    static final int REQUEST = 71;
    private static final int CMD_OPTICAL_ZOOM = 7;
    private static final int FRAME_TAG_OPTICAL_ZOOM = 3;
    private final Activity activity;
    private final HandlerThread thread = new HandlerThread("camera-frames");
    private final Handler handler;
    private final HandlerThread socketThread = new HandlerThread("camera-socket");
    private final Handler sender;
    private final HandlerThread jpegThread = new HandlerThread("camera-jpeg");
    private final Handler jpegDecoder;
    private static final class FpsRequest {
        final int min, max;
        FpsRequest(int min, int max) {
            this.min = min;
            this.max = max;
        }
    }
    private static final class StillShot {
        final int flashMode;
        final float optical;
        int failures;
        StillShot(int flashMode, float optical) {
            this.flashMode = flashMode;
            this.optical = optical;
        }
    }
    private static final class Client {
        final LocalSocket socket;
        final int peerPid;
        final boolean front;
        /** The back camera at its widest zoom ratio, the guest's "Back Ultra Wide Camera". */
        final boolean wide;
        // Camera handler only. Each shutter byte needs its own frame on a preview-only stream.
        final CameraMetering.Point point = new CameraMetering.Point();
        int bias;
        boolean scanning;
        int rotation;
        // Camera handler only. Tracks preview-only plain and flashed still captures independently.
        final CameraFlash.PreviewShotTracker previewShots = new CameraFlash.PreviewShotTracker();
        boolean retryingPreviewFlash;
        // Camera handler only. Keep separate captures until their reader
        // acquires an image, so reopening can retry them before newer shots.
        final ArrayDeque<StillShot> pendingStillShots = new ArrayDeque<>();
        final ArrayDeque<StillShot> submittedStills = new ArrayDeque<>();
        StillShot previewFlash;
        // Camera handler only. Acquired JPEG stills still decoding or awaiting socket delivery.
        int inFlightJpegStills;
        // Set by camera-peer when the guest opts in to tag-2 scene metadata packets.
        volatile boolean sceneMetaEnabled;
        boolean asked; // UI thread only, once per guest connection
        // The guest reads the frame sizes once, at the start of its connection: what it was
        // told, as the streams deliver them (before rotation), for every camera opened after.
        String sentCameraId;
        Size sentPreview, sentStill;
        boolean sentRotationSwap;
        Boolean sentStillJpeg;
        Float userGuestZoom;
        // One set of native stops per stream. Only the legacy peer also reads requestedOptical.
        List<Lens> lenses, highFpsLenses;
        Lens selected;
        // A handoff is not validated until this client receives both a result and an image,
        // even if camera loss or an open failure forces the session to be recreated.
        boolean pendingLensValidation;
        float focusedDiopters;
        boolean baselineHasFlash, baselineHasAutoFlash;
        volatile float requestedOptical;
        // Socket sender only. A change precedes the first frame from that reader.
        float sentOptical;
        volatile float maxGuestZoom = -1f;
        // Written only by the stream's socket reader thread; read by camera handler and mode 8 encoder.
        volatile FpsRequest requestedFps;
        // Written only by camera handler after validating the live Camera2 source and preview size.
        volatile boolean supportsHighFps, baselineHighFps;
        Client(LocalSocket socket, int peerPid, boolean front, boolean wide) {
            this.socket = socket;
            this.peerPid = peerPid;
            this.front = front;
            this.wide = wide;
        }
    }

    private LocalSocket bound;
    private volatile Client current;
    private final List<LocalSocket> encoders = new ArrayList<>();
    private final List<LocalSocket> zoomPeers = new ArrayList<>();
    private long zoomEpoch;
    private volatile long currentZoomEpoch;
    private volatile boolean closed;
    private volatile boolean paused;
    private boolean requestingPermission; // UI thread only
    /** Android's camera went from under an open stream: open it again on the next resume. */
    private volatile boolean lost;
    private Client activeClient;
    private Client torchHandoffClient;
    /** Camera handler only. Counts the opens and releases: a callback of an earlier one is stale. */
    private int generation;
    /** Timed retries, and hardware errors, since the last frame or resume. */
    private volatile int retries, errors;
    private static final int LIMIT = 5;
    private final Runnable retry = this::recover;
    private final TorchLink.CameraTorch torch = this::setTorch;
    private boolean torchOn; // Camera handler only
    private final CameraManager.AvailabilityCallback availability = new CameraManager.AvailabilityCallback() {
        // Any camera: with no concurrent cameras, letting another one go frees ours too.
        @Override public void onCameraAvailable(String id) { recover(); }
        @Override public void onCameraAccessPrioritiesChanged() { recover(); }
    };
    private CameraDevice camera;
    private CameraCharacteristics cameraInfo;
    private Source activeSource;
    private boolean cameraHasAutoFocus;
    private boolean cameraHasFlash;
    private float cameraAperture = 1.8f;
    private boolean stillReaderIsJpeg;
    private boolean previewDowngraded;
    private boolean stillDowngradedToYuv;
    private ImageReader reader;
    private ImageReader stillReader;
    private CameraCaptureSession session;
    private Integer cameraRotation;
    /** Baseline CONTROL_ZOOM_RATIO of the selected source (e.g., 0.6x for ultra-wide), or null for 1x. */
    private Float baseZoomRatio;
    /** CONTROL_ZOOM_RATIO for every request of the open camera, or null for none. */
    private Float zoomRatio;
    /** CONTROL_AE_TARGET_FPS_RANGE for high-FPS (> 30) preview/video requests, or null for default. */
    private android.util.Range<Integer> targetFpsRange;
    private int lastAfState = CaptureResult.CONTROL_AF_STATE_INACTIVE;
    private int lastAeState = CaptureResult.CONTROL_AE_STATE_INACTIVE;
    private CameraFlash.SceneMeta lastSceneMeta;
    private CameraFlash.SceneMeta lastSentSceneMeta;
    private int framesSinceSceneMeta;
    private int unstableAeFrames;
    private boolean lastKnownDarkScene;
    private boolean lastDarkCameraFront;
    private boolean afTimeoutScheduled;
    private final Runnable afCaptureTimeout = this::firePendingAfCaptures;
    private volatile Float pendingGuestZoom;
    private final Runnable applyZoomTask = this::applyPendingZoom;
    private String lastPhysicalId;
    private boolean firstResult;
    private boolean waitingForLens;
    private long lastFocusLogMs;
    private int lastLoggedAf = -1;
    private boolean lensChangeQueued;
    private final Runnable changeLens = this::applyOpticalZoom;
    private final Runnable lensTimeout = () -> {
        Client c = activeClient;
        if (!waitingForLens || c == null) return;
        if (c.selected != null) rejectLens(c, "no preview frame");
        else disconnect(c.socket); // Bound a baseline handoff that never produces a frame.
    };
    private StillShot activeFlash;
    private boolean waitingForAePrecapture;
    private boolean deferredFocusRelease;
    private long precaptureTriggerFrame = -1;
    private final Runnable aePrecaptureTimeout = this::finishAePrecapture;
    private static final long AE_PRECAPTURE_TIMEOUT_MS = 1500;
    private final Runnable previewFlashTimeout = this::recoverPreviewFlash;
    private static final long PREVIEW_FLASH_TIMEOUT_MS = 3000;
    /** The name the guest's ultrawide lens has in the capabilities and the D27 profile. */
    static final String ULTRA_WIDE = "Back Ultra Wide Camera";
    private int copyRotation;

    private final CameraCaptureSession.CaptureCallback previewCallback = new CameraCaptureSession.CaptureCallback() {
        @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest req, TotalCaptureResult result) {
            if (s != session) return;
            logCapture("preview", result);
            if (activeClient != null && activeClient.requestedOptical > 0) {
                observeLens(activeClient, result);
                if (s != session) return;
            }
            CaptureResult frame = activeCaptureResult(result);
            Integer af = frame == null ? null : frame.get(CaptureResult.CONTROL_AF_STATE);
            lastAfState = af == null ? CaptureResult.CONTROL_AF_STATE_INACTIVE : af;
            Integer ae = frame == null ? null : frame.get(CaptureResult.CONTROL_AE_STATE);
            lastAeState = ae == null ? CaptureResult.CONTROL_AE_STATE_INACTIVE : ae;
            maybeSendSceneMeta(frame);
            if (waitingForAePrecapture) {
                if (precaptureTriggerFrame >= 0 && result.getFrameNumber() >= precaptureTriggerFrame
                        && ae != null && CameraFlash.isAePrecaptureDone(ae)) {
                    finishAePrecapture();
                }
                return;
            }
            if (af != null && activeFlash == null) {
                Client active = activeClient;
                if (active != null && !active.pendingStillShots.isEmpty()
                        && af != CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN
                        && af != CaptureResult.CONTROL_AF_STATE_ACTIVE_SCAN) {
                    firePendingAfCaptures();
                }
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                String phys = result.get(CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID);
                if (phys != null && !phys.equals(lastPhysicalId)) {
                    lastPhysicalId = phys;
                    Log.i("iDroidCamera", "active physical camera -> " + phys
                            + (zoomRatio == null ? "" : " (zoom " + zoomRatio + ")"));
                }
            }
        }
    };

    CameraLink(Activity activity) throws IOException {
        this.activity = activity;
        File path = new File(Kernel.home(activity), "camera.sock");  // beside the root: where ikernel looks
        path.delete();  // only here: as this link closes, the next one's may be there
        LocalSocket socket = new LocalSocket(LocalSocket.SOCKET_STREAM);
        LocalServerSocket server = null;
        CameraManager manager = null;
        boolean availabilityRegistered = false;
        try {
            socket.bind(new LocalSocketAddress(path.toString(), LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(socket.getFileDescriptor());
            bound = socket;
            thread.start();
            handler = new Handler(thread.getLooper());
            manager = activity.getSystemService(CameraManager.class);
            if (manager != null) {
                manager.registerAvailabilityCallback(availability, handler);
                availabilityRegistered = true;
            }
            socketThread.start();
            sender = new Handler(socketThread.getLooper());
            jpegThread.start();
            jpegDecoder = new Handler(jpegThread.getLooper());
            final LocalServerSocket listener = server;
            new Thread(() -> serve(socket, listener), "camera-link").start();
        } catch (IOException | RuntimeException e) {
            bound = null;
            if (availabilityRegistered && manager != null) {
                try { manager.unregisterAvailabilityCallback(availability); } catch (RuntimeException ignored) {}
            }
            if (thread.isAlive()) thread.quitSafely();
            if (socketThread.isAlive()) socketThread.quitSafely();
            if (jpegThread.isAlive()) jpegThread.quitSafely();
            if (server != null) try { server.close(); } catch (IOException ignored) {}
            try { socket.close(); } catch (IOException ignored) {}
            throw e;
        }
    }

    private static final int ACCEPT_RETRIES = 3;
    private static final long ACCEPT_RETRY_MS = 100;

    private void serve(LocalSocket socket, LocalServerSocket server) {
        int failures = 0;
        try {
            while (!closed) {
                LocalSocket peer;
                try {
                    peer = server.accept();
                    failures = 0;
                } catch (IOException e) {
                    if (closed) break;
                    if (++failures > ACCEPT_RETRIES) {
                        Log.w("iDroidCamera", "Capture listener closed", e);
                        break;
                    }
                    Log.w("iDroidCamera", "Capture accept failed, retrying", e);
                    synchronized (this) {
                        if (closed) break;
                        try { wait(ACCEPT_RETRY_MS); }
                        catch (InterruptedException ie) {
                            Thread.currentThread().interrupt();
                            break;
                        }
                    }
                    continue;
                }
                if (closed) {
                    try { peer.close(); } catch (IOException ignored) {}
                    break;
                }
                new Thread(() -> handleClient(peer), "camera-peer").start();
            }
        } finally {
            synchronized (this) {
                if (bound == socket) bound = null;
            }
            try { server.close(); } catch (IOException ignored) {}
            try { socket.close(); } catch (IOException ignored) {}
        }
    }

    private void handleClient(LocalSocket peer) {
        Client client = null;
        try (LocalSocket socket = peer) {
            android.net.Credentials creds = socket.getPeerCredentials();
            if (creds.getUid() != android.os.Process.myUid()) return;
            int peerPid = creds.getPid();
            socket.setSoTimeout(5000);
            InputStream in = new LocalSocketInput(socket.getInputStream());
            int mode = in.read();
            if (mode == VideoEncoderLink.MODE_CAMERA_AVC
                    || mode == VideoEncoderLink.MODE_SCREEN_HEVC
                    || mode == VideoEncoderLink.MODE_CARPLAY_AVC) {
                int cameraRate = 30;
                synchronized (this) {
                    if (closed) return;
                    encoders.add(socket);
                    // Mode 8 is shared by cameracaptured and airplayd's ftvc display encoder;
                    // apply the camera's 60 fps rate only to encoder connections from the same
                    // process that owns a live 60 fps-capable camera stream.
                    if (mode == VideoEncoderLink.MODE_CAMERA_AVC && !paused && current != null
                            && current.peerPid == peerPid) {
                        FpsRequest req = current.requestedFps;
                        // Mode 8 can arrive before the handler switches off
                        // a slow telephoto. The original session has already
                        // validated its fallback pair for these wire sizes.
                        if (req != null && req.max == 60 && (current.supportsHighFps
                                || (current.requestedOptical > 0 && current.baselineHighFps))) cameraRate = 60;
                    }
                }
                try { VideoEncoderLink.serve(socket, mode, cameraRate); }
                finally {
                    synchronized (this) { encoders.remove(socket); }
                }
                return;
            }
            if (mode == 10) {
                // Rear zoom channel from /dev/idroid-camera-zoom:
                //   host -> guest handshake: float32 LE maxGuestZoom (1.0f if unavailable)
                //   guest -> host commands:  [1, float32 LE guestZoom]
                final Client owner;
                final long peerEpoch;
                synchronized (this) {
                    if (closed) return;
                    owner = current;
                    peerEpoch = zoomEpoch;
                    if (owner == null || owner.front || owner.requestedOptical > 0) {
                        // Do not advertise hardware zoom or accept commands before a rear stream
                        // exists; closing the socket prompts the guest to renegotiate once ready.
                        byte[] unavailable = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
                                .putFloat(1.0f).array();
                        socket.getOutputStream().write(unavailable);
                        return;
                    }
                    zoomPeers.add(socket);
                }
                try {
                    float maxZoom = rearMaxGuestZoom(owner);
                    if (peerEpoch != currentZoomEpoch) return;
                    byte[] handshake = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
                            .putFloat(maxZoom).array();
                    socket.getOutputStream().write(handshake);
                    socket.setSoTimeout(0);
                    int tag;
                    while ((tag = in.read()) == 1) {
                        byte[] raw = new byte[4];
                        if (!readFully(in, raw)) break;
                        float zoom = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN).getFloat();
                        if (Float.isFinite(zoom) && zoom > 0f) setZoomRatio(zoom, peerEpoch);
                    }
                } finally {
                    synchronized (this) { zoomPeers.remove(socket); }
                }
                return;
            }
            if (mode != 5 && mode != 6 && mode != 7) return;
            socket.setSoTimeout(0);
            client = new Client(socket, peerPid, mode == 7, mode == 6);
            Client previous;
            List<LocalSocket> staleZoomPeers = null;
            synchronized (this) {
                if (closed) return;
                previous = current;
                current = client;
                currentZoomEpoch = ++zoomEpoch;
                pendingGuestZoom = null;
                if (!zoomPeers.isEmpty()) staleZoomPeers = new ArrayList<>(zoomPeers);
            }
            if (staleZoomPeers != null) for (LocalSocket zp : staleZoomPeers) disconnect(zp);
            if (previous != null) {
                // The replacement may leave before open() releases the old camera.
                handler.post(() -> releaseCameraIf(previous));
                disconnect(previous.socket);
            }
            Client active = client;
            activity.runOnUiThread(() -> startWhenAllowed(active));
            DataInputStream commands = new DataInputStream(in);
            for (;;) {
                int command = commands.read();
                if (CameraFlash.isStillCommand(command)) {
                    final int flashMode = command;
                    handler.post(() -> captureStill(active, flashMode));
                } else if (command == CameraFlash.CMD_ENABLE_SCENE_META) {
                    active.sceneMetaEnabled = true;
                    handler.post(() -> {
                        if (activeClient == active) lastSentSceneMeta = null;
                    });
                } else if (command == CameraFlash.CMD_TARGET_FPS) {
                    int minFps = commands.readUnsignedByte(), maxFps = commands.readUnsignedByte();
                    active.requestedFps = new FpsRequest(minFps, maxFps);
                    handler.post(() -> applyTargetFps(active));
                } else if (command == CMD_OPTICAL_ZOOM && !active.front) {
                    float zoom = Float.intBitsToFloat(Integer.reverseBytes(commands.readInt()));
                    if (Float.isFinite(zoom) && zoom >= 1)
                        handler.post(() -> requestOpticalZoom(active, zoom));
                } else if (command >= 128) {
                    int width = commands.readUnsignedShort(), height = commands.readUnsignedShort();
                    handler.post(() -> meter(active, command, width, height));
                } else if (command == CameraMetering.CLEAR_POINT || command >= 64)
                    handler.post(() -> meter(active, command, 0, 0));
                else break;
            }
        } catch (IOException e) {
            if (!closed) Log.w("iDroidCamera", "Capture connection closed", e);
        } finally {
            if (client != null) {
                Client finishing = client;
                boolean wasCurrent;
                List<LocalSocket> staleZoomPeers = null;
                synchronized (this) {
                    wasCurrent = (current == finishing);
                    if (wasCurrent) {
                        current = null;
                        currentZoomEpoch = ++zoomEpoch;
                        pendingGuestZoom = null;
                        if (!zoomPeers.isEmpty()) staleZoomPeers = new ArrayList<>(zoomPeers);
                    }
                }
                if (wasCurrent) Log.i("iDroidCamera", "stream ended" + (paused ? " while away" : ""));
                if (staleZoomPeers != null) for (LocalSocket zp : staleZoomPeers) disconnect(zp);
                if (wasCurrent) handler.post(() -> releaseCameraIf(finishing));
            }
        }
    }

    private static boolean readFully(InputStream in, byte[] dst) throws IOException {
        int off = 0;
        while (off < dst.length) {
            int n = in.read(dst, off, dst.length - off);
            if (n < 0) return false;
            off += n;
        }
        return true;
    }

    private void startWhenAllowed(Client client) {
        if (closed || paused || current != client || requestingPermission) return;
        if (granted()) handler.post(() -> open(client));
        else if (!client.asked) {
            client.asked = requestingPermission = true;
            activity.requestPermissions(new String[]{Manifest.permission.CAMERA}, REQUEST);
        }
    }

    private boolean granted() {
        return activity.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED;
    }

    void permissionResult(boolean allowed) {
        requestingPermission = false;
        Client client = current;
        if (closed || client == null) return;
        client.asked = true;
        if (allowed) handler.post(() -> open(client));
        // A denial must not cut the guest socket. The user can grant access in Android
        // settings and return to the same preview without relaunching Camera.
        else if (!paused) android.widget.Toast.makeText(activity, R.string.camera_permission_off,
                android.widget.Toast.LENGTH_LONG).show();
    }

    private void open(Client client) {
        open(client, false);
    }

    private void open(Client client, boolean torchHandoff) {
        if (closed || paused || current != client || !granted()) return;
        if (torchHandoff || client.selected != null) client.pendingLensValidation = true;
        releaseCamera(torchHandoff);
        lost = false;
        handler.removeCallbacks(retry);
        final int opened = generation;
        activeClient = client;
        if (client.front != lastDarkCameraFront) {
            lastKnownDarkScene = false;
            lastDarkCameraFront = client.front;
        }
        CameraManager manager = activity.getSystemService(CameraManager.class);
        if (manager == null) { disconnect(client.socket); return; }
        try {
            boolean preferWide = !client.front && Device.current(activity) == Device.PHONE
                    && activity.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(PREFER_WIDE, false);
            Request request = client.front ? Request.FRONT : client.wide ? Request.WIDE
                    : preferWide ? Request.PREFER_WIDE : Request.BACK;
            Source original = sources(activity, manager, request, client.sentCameraId).selected();
            if (original != null) {
                client.baselineHasFlash = Boolean.TRUE.equals(
                        original.info.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
                client.baselineHasAutoFlash = client.baselineHasFlash && supportsMode(original.info,
                        CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                        CaptureRequest.CONTROL_AE_MODE_ON_AUTO_FLASH);
                if (!client.front && client.lenses == null) client.lenses = opticalLenses(manager, original);
                Lens lens = client.selected;
                waitingForLens = client.pendingLensValidation;
                if (waitingForLens) handler.postDelayed(lensTimeout, 4000);
                Source source = lens == null ? original : physicalSource(manager, original, lens, client);
                if (source == null) {
                    rejectLens(client, "incompatible stream dimensions");
                    return;
                }
                CameraCharacteristics info = source.info;
                Integer mount = info.get(CameraCharacteristics.SENSOR_ORIENTATION);
                int degrees = mount == null ? 0 : (mount + 270) % 360;
                Integer rotation = scalerRotation(info, degrees);
                int softwareRotation = rotation != null && rotation != CaptureRequest.SCALER_ROTATE_AND_CROP_NONE
                        ? 0 : degrees;
                boolean hasFlash = Boolean.TRUE.equals(info.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
                // Keep receiving torch commands even if a standalone
                // physical output must return to the original LED owner.
                TorchLink.cameraOpening(source.id, !client.front && (hasFlash || client.baselineHasFlash), torch);
                torchHandoffClient = null;
                manager.openCamera(source.id, new CameraDevice.StateCallback() {
                    @Override public void onOpened(CameraDevice device) {
                        if (opened != generation || current != client || closed || paused) {
                            device.close();
                            return;
                        }
                        camera = device;
                        client.rotation = degrees;
                        cameraInfo = info;
                        activeSource = source;
                        Float minFocus = info.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                        cameraHasAutoFocus = minFocus != null && minFocus > 0f;
                        cameraHasFlash = hasFlash;
                        float[] apertures = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES);
                        cameraAperture = (apertures != null && apertures.length > 0 && apertures[0] > 0f)
                                ? apertures[0] : 1.8f;
                        cameraRotation = rotation;
                        baseZoomRatio = source.zoom;
                        firstResult = true;
                        if (!client.front) {
                            float maxGuest = sourceMaxGuestZoom(original);
                            float prevMax = client.maxGuestZoom;
                            client.maxGuestZoom = maxGuest;
                            if (prevMax > 0f && Math.abs(prevMax - maxGuest) > 0.01f)
                                resetZoomPeers();
                        }
                        Float guestZoom = null;
                        if (!client.front && client.requestedOptical == 0)
                            guestZoom = pendingGuestZoom != null ? pendingGuestZoom : client.userGuestZoom;
                        zoomRatio = lens == null ? resolveZoom(info, baseZoomRatio, guestZoom) : null;
                        if (guestZoom != null && zoomRatio != null) client.userGuestZoom = guestZoom;
                        targetFpsRange = null;
                        copyRotation = softwareRotation;
                        startPreview(client, source);
                    }
                    @Override public void onDisconnected(CameraDevice device) {
                        if (opened != generation) { device.close(); return; }
                        if (lens != null) {
                            device.close();
                            rejectLens(client, "disconnected");
                            return;
                        }
                        if (camera == device || camera == null) releaseCamera();
                        if (camera != device) device.close();
                        Log.w("iDroidCamera", "Android took the camera away");
                        lose();  // the guest stays: iOS does not reconnect a cut stream
                    }
                    @Override public void onError(CameraDevice device, int error) {
                        if (opened != generation) { device.close(); return; }
                        Log.w("iDroidCamera", "Camera error " + error);
                        if (lens != null) {
                            device.close();
                            rejectLens(client, "open error " + error);
                            return;
                        }
                        if (camera == device || camera == null) releaseCamera();
                        if (camera != device) device.close();
                        if (error == ERROR_CAMERA_DEVICE || error == ERROR_CAMERA_SERVICE) errors++;
                        lose();
                    }
                }, handler);
                return;
            }
            // During Camera2 provider restart even a previously opened ID may
            // temporarily disappear. Preserve the wire sizes and retry on availability.
            if (client.sentPreview != null) {
                Log.w("iDroidCamera", "Waiting for camera " + client.sentCameraId + " to reappear");
                releaseCamera();
                lose();
                return;
            }
        } catch (CameraAccessException | SecurityException | IllegalArgumentException e) {
            Log.w("iDroidCamera", "Cannot open requested camera", e);
            if (client.selected != null) {
                rejectLens(client, "open rejected");
                return;
            }
            releaseCamera();
            if (e instanceof CameraAccessException ||
                    (e instanceof IllegalArgumentException && client.sentPreview != null)) {
                lose();
                return;
            }
        }
        disconnect(client.socket);
    }

    private static Size[] yuvSizes(CameraCharacteristics info) {
        StreamConfigurationMap map = info.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        return map == null ? null : map.getOutputSizes(ImageFormat.YUV_420_888);
    }

    private static Size[] jpegSizes(CameraCharacteristics info) {
        StreamConfigurationMap map = info.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        return map == null ? null : map.getOutputSizes(ImageFormat.JPEG);
    }

    private static boolean supportsSize(Size[] sizes, Size wanted) {
        if (sizes == null || wanted == null) return false;
        for (Size s : sizes) if (s.equals(wanted)) return true;
        return false;
    }

    private static Size previewSize(Context context, Size[] sizes) {
        if (!constrainedMemory(context)) {
            // On 12 GB+ phones, prefer 1920x1440 (2K 4:3) for a sharper viewfinder.
            Size hiRes = selectSize(sizes, 1920, 1440);
            if (hiRes != null) return hiRes;
        }
        return displayPreviewSize(context, sizes);
    }

    private static Size displayPreviewSize(Context context, Size[] sizes) {
        int w = 0, h = 0;
        DisplayManager dm = context.getSystemService(DisplayManager.class);
        Display display = dm == null ? null : dm.getDisplay(Display.DEFAULT_DISPLAY);
        if (display != null) {
            Display.Mode mode = display.getMode();
            w = mode.getPhysicalWidth();
            h = mode.getPhysicalHeight();
        }
        if (w <= 0 || h <= 0) {
            DisplayMetrics metrics = context.getResources().getDisplayMetrics();
            w = metrics.widthPixels;
            h = metrics.heightPixels;
        }
        if (w <= 0 || h <= 0) {
            w = 1920;
            h = 1080;
        }
        // Camera2 PREVIEW is bounded by the display and 1080p when paired with maximum YUV.
        return selectSize(sizes, Math.min(1920, Math.max(w, h)),
                          Math.min(1080, Math.min(w, h)));
    }

    private static boolean constrainedMemory(Context context) {
        ActivityManager am = context.getSystemService(ActivityManager.class);
        if (am == null) return false;
        ActivityManager.MemoryInfo info = new ActivityManager.MemoryInfo();
        am.getMemoryInfo(info);
        // 8 GB phones expose ~7.3–7.8 GiB totalMem; 12 GB+ phones expose >10.5 GiB.
        return info.totalMem > 0 && info.totalMem <= 9L * 1024 * 1024 * 1024;
    }

    private static Size stillSize(Context context, CameraCharacteristics info, Size[] sizes) {
        // On 8 GB devices, pairing a 12 MP YUV_420_888 burst stream with preview causes
        // Android's camera HAL (DMA-BUF/ISP rings), ImageReader, and guest pixel-buffer
        // pools to spike hundreds of megabytes and trigger Android LMK seconds after
        // opening Camera. Reuse the preview stream for stills on 8 GB phones, falling
        // back to the smallest valid YUV size if no preview size fits the display.
        if (constrainedMemory(context)) {
            Size preview = previewSize(context, sizes);
            if (preview != null) return preview;
            return selectSmallestSize(sizes, 4096, 3072);
        }
        int[] caps = info.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
        if (caps != null) {
            for (int cap : caps)
                if (cap == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE)
                    return selectSize(sizes, 4096, 3072);
        }
        return previewSize(context, sizes);
    }

    static Size selectSmallestSize(Size[] sizes, int maxLongSide, int maxShortSide) {
        Size best = null;
        long bestArea = Long.MAX_VALUE;
        for (Size size : sizes) {
            int w = size.getWidth(), h = size.getHeight();
            long longSide = Math.max(w, h), shortSide = Math.min(w, h);
            if (((w | h) & 1) != 0 || longSide > maxLongSide || shortSide > maxShortSide) continue;
            long area = (long) w * h;
            if (area < bestArea) {
                best = size;
                bestArea = area;
            }
        }
        return best;
    }

    // Prefer pixels that survive the guest sensor's 4:3 crop within the stream's budget.
    static Size selectSize(Size[] sizes, int maxLongSide, int maxShortSide) {
        Size best = null;
        long bestUsable = 0, bestArea = Long.MAX_VALUE;
        for (Size size : sizes) {
            int w = size.getWidth(), h = size.getHeight();
            long area = (long) w * h;
            long longSide = Math.max(w, h), shortSide = Math.min(w, h);
            if (((w | h) & 1) != 0 || longSide > maxLongSide || shortSide > maxShortSide) continue;
            long usable = Math.min(longSide, shortSide * 4 / 3) * Math.min(shortSide, longSide * 3 / 4);
            if (usable > bestUsable || (usable == bestUsable && area < bestArea)) {
                best = size;
                bestUsable = usable;
                bestArea = area;
            }
        }
        return best;
    }

    /**
     * The lowest CONTROL_ZOOM_RATIO of a camera whose range goes below 1x (a logical camera that
     * switches to its ultrawide lens there, as the S24 Ultra's back camera does at 0.6x), or null.
     */
    static Float widestZoom(CameraCharacteristics info) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return null;
        android.util.Range<Float> range = info.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        if (range == null || range.getLower() == null || range.getLower() >= 0.95f) return null;
        return range.getLower();
    }

    private static final class Source {
        final String id;
        final CameraCharacteristics info;
        final Size[] sizes;
        final Size still;
        final Float zoom;

        Source(String id, CameraCharacteristics info, Size[] sizes, Size still, Float zoom) {
            this.id = id;
            this.info = info;
            this.sizes = sizes;
            this.still = still;
            this.zoom = zoom;
        }
    }

    // Use the same selection for fwprep's inventory and the live stream. At open, stop
    // on the requested lens. Keep the first rear source as fallback for a stale preference.
    private static CameraSelection<Source> sources(Context context, CameraManager manager,
            Request request, String fixedId) throws CameraAccessException {
        CameraSelection<Source> cameras = new CameraSelection<>(request);
        for (String id : manager.getCameraIdList()) {
            // A resumed connection cannot renegotiate sizes if a preference changed while away.
            if (fixedId != null && !fixedId.equals(id)) continue;
            CameraCharacteristics info;
            try {
                info = manager.getCameraCharacteristics(id);
            } catch (IllegalArgumentException e) {
                // This ID disappeared after getCameraIdList(). Keep any rear fallback
                // and check the remaining IDs for the requested lens.
                continue;
            }
            Integer facing = info.get(CameraCharacteristics.LENS_FACING);
            if (facing == null || (facing != CameraCharacteristics.LENS_FACING_FRONT &&
                                  facing != CameraCharacteristics.LENS_FACING_BACK)) continue;
            boolean front = facing == CameraCharacteristics.LENS_FACING_FRONT;
            Float zoom = !front && request != Request.BACK && request != Request.FRONT ? widestZoom(info) : null;
            if (!cameras.needs(front, zoom != null)) continue;
            Size[] sizes = yuvSizes(info);
            if (sizes == null) continue;
            Size still = stillSize(context, info, sizes);
            if (still == null) continue;
            cameras.add(new Source(id, info, sizes, still, zoom), front, zoom != null);
            if (cameras.complete()) break;
        }
        return cameras;
    }

    static JSONObject capabilities(Context context) throws CameraAccessException, JSONException {
        return capabilities(context, false);
    }

    static JSONObject capabilities(Context context, boolean noUltraWide) throws CameraAccessException, JSONException {
        CameraManager manager = context.getSystemService(CameraManager.class);
        JSONObject lenses = new JSONObject();
        if (manager == null) return lenses;
        CameraSelection<Source> cameras = sources(context, manager, Request.INVENTORY, null);
        boolean preferWide = Device.current(context) == Device.PHONE
                && context.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(PREFER_WIDE, false);
        Source backFpsSource = CameraSelection.rearCapabilitySource(preferWide, cameras.back, cameras.wide);
        if (cameras.front != null) lenses.put("Front Camera", lens(context, cameras.front, cameras.front));
        if (cameras.back != null) {
            JSONObject back = lens(context, cameras.back, backFpsSource);
            // INVENTORY may carry the ultra-wide minimum on the normal back source.
            Source baseline = preferWide && cameras.wide != null ? cameras.wide
                    : new Source(cameras.back.id, cameras.back.info, cameras.back.sizes, cameras.back.still, null);
            back.put("opticalZoomMax", CameraSelection.maximum(opticalLenses(manager, baseline)));
            lenses.put("Back Camera", back);
        }
        if (!noUltraWide && cameras.wide != null) {
            CameraCharacteristics info = cameras.wide.info;
            Size still = cameras.wide.still;
            float[] focal = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
            Float zoom = cameras.wide.zoom;
            // The logical camera's stream at its widest zoom: its size, and a focal length
            // scaled by the ratio. Aperture, pixel size and focus are the ultra wide sensor's
            // own where Camera2 names it (the widest of the physical cameras), else left out
            // rather than taken from the wide lens.
            JSONObject wide = new JSONObject();
            wide.put("opticalZoomMax", CameraSelection.maximum(opticalLenses(manager, cameras.wide)));
            wide.put("width", still.getWidth()).put("height", still.getHeight());
            int maxFps = advertisedMaxFrameRate(context, cameras.wide);
            if (maxFps > 30) wide.put("maxFrameRate", maxFps);
            if (focal != null && focal.length > 0) wide.put("FocalLength", focal[0] * zoom);
            CameraCharacteristics ultra = widestPhysical(manager, info);
            if (ultra != null) {
                float[] uApertures = ultra.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES);
                SizeF uPhysical = ultra.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
                Float uFocus = ultra.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                double uPixelSize = uPhysical == null ? 0.0 : CameraLensGeometry.effectivePixelSizeUm(
                        uPhysical.getWidth(), uPhysical.getHeight(), still.getWidth(), still.getHeight());
                if (uPixelSize > 0.0) wide.put("PixelSize", uPixelSize);
                if (uApertures != null && uApertures.length > 0) wide.put("LensFNumber", uApertures[0]);
                if (uFocus != null) wide.put("hasAutoFocus", uFocus > 0);
            }
            lenses.put(ULTRA_WIDE, wide);
        }
        return lenses;
    }

    private static JSONObject lens(Context context, Source source, Source fpsSource) throws JSONException {
        CameraCharacteristics info = source.info;
        Size still = source.still;
        JSONObject lens = new JSONObject();
        lens.put("width", still.getWidth()).put("height", still.getHeight());
        int maxFps = advertisedMaxFrameRate(context, fpsSource);
        if (maxFps > 30) lens.put("maxFrameRate", maxFps);
        float[] focal = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        float[] apertures = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES);
        SizeF physical = info.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        double pixelSize = physical == null ? 0.0 : CameraLensGeometry.effectivePixelSizeUm(
                physical.getWidth(), physical.getHeight(), still.getWidth(), still.getHeight());
        if (pixelSize > 0.0) lens.put("PixelSize", pixelSize);
        if (focal != null && focal.length > 0) lens.put("FocalLength", focal[0]);
        if (apertures != null && apertures.length > 0) lens.put("LensFNumber", apertures[0]);
        Float focus = info.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
        if (focus != null) lens.put("hasAutoFocus", focus > 0);
        return lens;
    }

    // Compare field of view across different sensor sizes.
    private static CameraCharacteristics widestPhysical(CameraManager manager, CameraCharacteristics logical) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return null;
        float best = field(logical);
        CameraCharacteristics widest = null;
        for (String id : logical.getPhysicalCameraIds()) {
            try {
                CameraCharacteristics c = manager.getCameraCharacteristics(id);
                float candidate = field(c);
                if (candidate > 0 && candidate < best) {
                    best = candidate;
                    widest = c;
                }
            } catch (CameraAccessException | IllegalArgumentException | SecurityException e) {
                // An inaccessible physical ID cannot establish the baseline.
            }
        }
        return widest;
    }

    private static Integer scalerRotation(CameraCharacteristics info, int degrees) {
        if (degrees == 0 || Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return null;
        int[] modes = info.get(CameraCharacteristics.SCALER_AVAILABLE_ROTATE_AND_CROP_MODES);
        if (modes == null) return null;
        int wanted = degrees == 90 ? CaptureRequest.SCALER_ROTATE_AND_CROP_90
                : degrees == 180 ? CaptureRequest.SCALER_ROTATE_AND_CROP_180 : CaptureRequest.SCALER_ROTATE_AND_CROP_270;
        for (int mode : modes) if (mode == wanted) return mode;
        return CaptureRequest.SCALER_ROTATE_AND_CROP_NONE;
    }

    private void meter(Client client, int command, int width, int height) {
        if (current != client) return;
        boolean clear = command == CameraMetering.CLEAR_POINT;
        boolean focus = false;
        if (clear || command >= 128) {
            if (!clear && (width == 0 || height == 0)) return;
            focus = client.point.update(command, width, height);
        } else client.bias = command;
        if (activeClient != client || session == null || activeFlash != null) return;
        if (clear && client.scanning) {
            handler.removeCallbacks(releaseFocus);
            releaseFocus.run();
            return;
        }
        try {
            repeatPreview(client, focus);
        } catch (CameraAccessException | IllegalStateException | IllegalArgumentException e) {
            Log.w("iDroidCamera", "Cannot update metering", e);
        }
    }

    // Cancel in AUTO before rebuilding the repeating request with the
    // template's normal AF mode. A session close discards the pending release.
    private final Runnable releaseFocus = () -> {
        if (activeClient == null || session == null) return;
        if (activeFlash != null) {
            deferredFocusRelease = true;
            return;
        }
        try {
            try {
                triggerFocus(CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
            } finally {
                activeClient.scanning = false;
                repeatPreview(activeClient, false);
                TorchLink.cameraTorchSet(torch, torchOn);
            }
        } catch (CameraAccessException | IllegalStateException | IllegalArgumentException e) {
            Log.w("iDroidCamera", "Cannot release focus", e);
        }
    };

    private void triggerFocus(int action) throws CameraAccessException {
        CaptureRequest.Builder builder = requestBuilder(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface());
        builder.set(CaptureRequest.CONTROL_AF_TRIGGER, action);
        session.capture(builder.build(), null, handler);
    }

    private void repeatPreview(Client client, boolean focus) throws CameraAccessException {
        // Continuous START may lock the old distance. Without AUTO, leave
        // the advertised template mode running with the new regions.
        boolean scan = focus && supported(cameraInfo.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AF))
                && supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES,
                                CaptureRequest.CONTROL_AF_MODE_AUTO);
        if (scan) {
            handler.removeCallbacks(releaseFocus);
            client.scanning = true;
            handler.postDelayed(releaseFocus, 3000);
        }
        CaptureRequest preview = request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface());
        session.setRepeatingRequest(preview, previewCallback, handler);
        if (scan) {
            triggerFocus(CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
            triggerFocus(CaptureRequest.CONTROL_AF_TRIGGER_START);
        }
    }

    private static boolean supported(Integer count) { return count != null && count > 0; }

    private void applyMetering(Client client, CaptureRequest.Builder builder) {
        CameraCharacteristics info = cameraInfo;
        if (client.bias != 0) {
            Range<Integer> range = info.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE);
            Rational step = info.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP);
            if (range != null && step != null && step.floatValue() > 0)
                builder.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION,
                        range.clamp(Math.round((client.bias - 96) / (6 * step.floatValue()))));
        }
        // CANCEL must still use AUTO after the point has been cleared.
        if (client.scanning) builder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO);
        if (!client.point.hasPoint()) return;
        Rect sensor = info.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
        if (sensor == null || sensor.isEmpty()) return;
        boolean swap = copyRotation == 90 || copyRotation == 270;
        CameraMetering box = new CameraMetering(sensor.width(), sensor.height(),
                swap ? reader.getHeight() : reader.getWidth(), swap ? reader.getWidth() : reader.getHeight(),
                client.point.cropWidth, client.point.cropHeight, client.rotation, client.point.command);
        MeteringRectangle[] regions = {new MeteringRectangle(sensor.left + box.left, sensor.top + box.top,
                box.size, box.size, MeteringRectangle.METERING_WEIGHT_MAX)};
        if (supported(info.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AE)))
            builder.set(CaptureRequest.CONTROL_AE_REGIONS, regions);
        if (supported(info.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AF))) {
            builder.set(CaptureRequest.CONTROL_AF_REGIONS, regions);
        }
    }

    private static boolean supportsMode(CameraCharacteristics info, CameraCharacteristics.Key<int[]> key, int wanted) {
        return info != null && CameraMetering.hasMode(info.get(key), wanted);
    }

    private static float field(CameraCharacteristics info) {
        float[] f = info.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        SizeF sensor = info.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        return f == null || f.length == 0 || sensor == null ? 0
                : CameraSelection.relativeField(f[0], sensor.getWidth(), sensor.getHeight());
    }

    private static List<Lens> opticalLenses(CameraManager manager, Source source) {
        List<Lens> lenses = new ArrayList<>();
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P || source == null) return lenses;
        float base = field(source.info);
        if (!(base > 0)) return lenses;
        try {
            List<String> standalone = Arrays.asList(manager.getCameraIdList());
            if (source.zoom != null) {
                CameraCharacteristics ultra = widestPhysical(manager, source.info);
                if (ultra == null || !(field(ultra) > 0)) return lenses;
                base = field(ultra);
            }
            for (String id : source.info.getPhysicalCameraIds()) {
                try {
                    CameraCharacteristics c = manager.getCameraCharacteristics(id);
                    float factor = field(c) / base;
                    if (!(factor > 1.05f && factor <= 128) ||
                            !Integer.valueOf(CameraCharacteristics.LENS_FACING_BACK).equals(
                                    c.get(CameraCharacteristics.LENS_FACING))) continue;
                    Float closest = c.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                    Integer calibration = c.get(CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION);
                    boolean calibrated = calibration != null &&
                            calibration != CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED;
                    boolean flash = Boolean.TRUE.equals(c.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
                    lenses.add(new Lens(id, factor, calibrated && closest != null ? closest : 0,
                            standalone.contains(id), flash));
                } catch (CameraAccessException | IllegalArgumentException | SecurityException e) {
                    // A hidden physical ID may be unavailable to this app.
                }
            }
        } catch (CameraAccessException | SecurityException e) {
            lenses.clear();
        }
        return lenses;
    }

    private static Source physicalSource(CameraManager manager, Source base, Lens lens, Client client)
            throws CameraAccessException {
        CameraCharacteristics c = manager.getCameraCharacteristics(lens.id);
        Integer mount = c.get(CameraCharacteristics.SENSOR_ORIENTATION);
        int degrees = mount == null ? 0 : (mount + 270) % 360;
        Integer rotation = scalerRotation(c, degrees);
        int software = rotation != null && rotation != CaptureRequest.SCALER_ROTATE_AND_CROP_NONE ? 0 : degrees;
        if ((software == 90 || software == 270) != client.sentRotationSwap) return null;
        Size[] sizes = yuvSizes(c);
        if (!java.util.Objects.equals(c.get(CameraCharacteristics.SENSOR_ORIENTATION),
                base.info.get(CameraCharacteristics.SENSOR_ORIENTATION))
                || !supportsSize(sizes, client.sentPreview)
                || (!supportsSize(sizes, client.sentStill) && !supportsSize(jpegSizes(c), client.sentStill)))
            return null;
        return new Source(lens.standalone ? lens.id : base.id, c, sizes, client.sentStill, null);
    }

    // The dimensions are fixed for the life of the connection. Cache the
    // compatible subset separately so returning to 30 fps restores all stops.
    private List<Lens> eligibleLenses(Client client, FpsRequest fps) {
        if (fps == null || fps.max != 60) return client.lenses;
        if (client.highFpsLenses == null) {
            client.highFpsLenses = new ArrayList<>();
            CameraManager manager = activity.getSystemService(CameraManager.class);
            if (manager == null) return client.highFpsLenses;
            for (Lens lens : client.lenses) {
                try {
                    CameraCharacteristics info = manager.getCameraCharacteristics(lens.id);
                    Size preview = client.sentPreview, still = client.sentStill;
                    boolean jpeg = !still.equals(preview) && supportsSize(jpegSizes(info), still);
                    Size[] sizes = yuvSizes(info);
                    if (supportsSize(sizes, preview) && (jpeg || supportsSize(sizes, still))
                            && resolveFpsRange(info, preview, still, jpeg, fps) != null)
                        client.highFpsLenses.add(lens);
                } catch (CameraAccessException | IllegalArgumentException | SecurityException e) {
                    // This output cannot be verified at 60 fps.
                }
            }
        }
        return client.highFpsLenses;
    }

    private void requestOpticalZoom(Client client, float zoom) {
        if (client != current || closed || client.front) return;
        boolean first = client.requestedOptical == 0;
        if (first) Log.i("iDroidCamera", "stream zoom enabled mode=" + (client.wide ? 6 : 5)
                + " initial=" + zoom);
        client.requestedOptical = zoom;
        if (first) {
            resetZoomPeers();
            client.userGuestZoom = null;
            if (activeClient == client && !java.util.Objects.equals(zoomRatio, baseZoomRatio)) {
                zoomRatio = baseZoomRatio;
                if (session != null) {
                    open(client);
                    return;
                }
            }
        }
        if (activeClient == client && session != null) scheduleLensChange();
    }

    private void scheduleLensChange() {
        // Coalesce updates without starving a continuous slider drag.
        if (lensChangeQueued) return;
        lensChangeQueued = true;
        handler.postDelayed(changeLens, 100);
    }

    private void applyOpticalZoom() {
        lensChangeQueued = false;
        Client c = activeClient;
        if (c == null || current != c || paused || closed || c.requestedOptical <= 0
                || c.lenses == null || session == null || c.sentPreview == null) return;
        StillShot head = c.pendingStillShots.peekFirst();
        if (head != null && !needsBaseline(c, head) && !waitingForLens) {
            // Exposure may have settled while this decision waited. Resume the
            // earlier shutter even when a newer slider position wants another lens.
            int beforeCapture = generation;
            preparePendingStill(c);
            if (generation != beforeCapture || activeClient != c || session == null) return;
            head = c.pendingStillShots.peekFirst();
        }
        boolean forShutter = head != null && needsBaseline(c, head);
        boolean torchRequested = TorchLink.isCurrentCameraRequest(torch, true);
        List<Lens> eligible = eligibleLenses(c, c.requestedFps);
        // A wider source can always be cropped. Do not apply hysteresis
        // or a later slider position to a waiting zoom-out shutter.
        Lens next = forShutter ? null : CameraSelection.selectLens(
                eligible, c.requestedOptical, c.selected, c.focusedDiopters, torchRequested);
        Log.d("iDroidCamera", "zoom decision requested=" + c.requestedOptical
                + " current=" + (c.selected == null ? "baseline" : c.selected.id)
                + " target=" + (next == null ? "baseline" : next.id)
                + " native=" + (next == null ? 1 : next.factor)
                + " max=" + CameraSelection.maximum(eligible) + " focusedD=" + c.focusedDiopters
                + " pendingStills=" + (c.submittedStills.size() + c.pendingStillShots.size())
                + " flash=" + (activeFlash == null ? 0 : activeFlash.flashMode));
        if (next == c.selected) {
            if (next == null && !torchRequested && c.requestedOptical > 1) {
                Lens farther = CameraSelection.selectLens(eligible, c.requestedOptical, null, 0);
                if (farther != null)
                    Log.i("iDroidCamera", "Keeping baseline for close focus (" + c.focusedDiopters
                            + " D, lens " + farther.id + " limit " + farther.closestDiopters + " D)");
            }
            return;
        }
        if (activeFlash != null || c.previewShots.isBusyForNextFlash() ||
                (!forShutter && head != null) || c.inFlightJpegStills != 0 || !c.submittedStills.isEmpty()) {
            scheduleLensChange();
            return;
        }
        Log.i("iDroidCamera", "optical request " + c.requestedOptical + " -> " +
                (next != null ? next.id + " native " + next.factor : "baseline"));
        c.pendingLensValidation = true;
        c.selected = next;
        open(c, true);
    }

    private void rejectLens(Client client, String reason) {
        restoreBaseline(client, reason, false);
    }

    private void restoreBaseline(Client client, String reason, boolean highFpsOnly) {
        Lens lens = client.selected;
        if (lens == null || client != current || client != activeClient) return;
        Log.w("iDroidCamera", "Physical camera " + lens.id + " unavailable (" + reason + "), restoring baseline");
        if (!highFpsOnly) client.lenses.remove(lens);
        if (client.highFpsLenses != null) client.highFpsLenses.remove(lens);
        // Preserve the requested factor. The restored session will try the
        // next compatible lens even if the guest never moves the slider.
        client.pendingLensValidation = true;
        client.selected = null;
        releaseCamera(true);
        handler.post(() -> open(client, true));
    }

    // Only log capture metadata. Bound AF transitions to 5/s, with a
    // periodic sample for a stationary scene and an unthrottled still result.
    private void logCapture(String kind, TotalCaptureResult result) {
        Client c = activeClient;
        if (c == null || current != c || camera == null || !Log.isLoggable("iDroidCamera", Log.DEBUG)) return;
        CaptureResult frame = result;
        Lens lens = c.selected;
        if (lens != null && !lens.standalone && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            CaptureResult physical = result.getPhysicalCameraResults().get(lens.id);
            if (physical != null) frame = physical;
        }
        Integer af = frame.get(CaptureResult.CONTROL_AF_STATE);
        int state = af != null ? af : -1;
        long now = android.os.SystemClock.elapsedRealtime();
        if ("preview".equals(kind)) {
            if (now - lastFocusLogMs < (state == lastLoggedAf ? 2000 : 200)) return;
            lastFocusLogMs = now;
            lastLoggedAf = state;
        }
        String physicalId = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q
                ? result.get(CaptureResult.LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID) : null;
        Log.d("iDroidCamera", kind + " gen=" + generation + " frame=" + result.getFrameNumber()
                + " opened=" + camera.getId() + " active=" + physicalId
                + " bound=" + (lens == null ? "-" : lens.id) + " requested=" + c.requestedOptical
                + " focalMm=" + frame.get(CaptureResult.LENS_FOCAL_LENGTH)
                + " zoom=" + (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                        ? frame.get(CaptureResult.CONTROL_ZOOM_RATIO) : null)
                + " crop=" + frame.get(CaptureResult.SCALER_CROP_REGION)
                + " afMode=" + frame.get(CaptureResult.CONTROL_AF_MODE) + " af=" + state
                + " focusD=" + frame.get(CaptureResult.LENS_FOCUS_DISTANCE)
                + " iso=" + frame.get(CaptureResult.SENSOR_SENSITIVITY)
                + " expNs=" + frame.get(CaptureResult.SENSOR_EXPOSURE_TIME));
    }

    private CaptureResult activeCaptureResult(TotalCaptureResult result) {
        Client client = activeClient;
        Lens lens = client == null ? null : client.selected;
        if (lens != null && !lens.standalone && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            return result.getPhysicalCameraResults().get(lens.id);
        }
        return result;
    }

    private void observeLens(Client client, TotalCaptureResult result) {
        CaptureResult actual = activeCaptureResult(result);
        if (actual == null) return;
        Lens lens = client.selected;
        // Logical results can describe another sensor. Compare a bound
        // physical output only against its own metadata.
        if (firstResult && lens != null) {
            Rect crop = actual.get(CaptureResult.SCALER_CROP_REGION);
            Rect sensor = cameraInfo.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
            Float ratio = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                    ? actual.get(CaptureResult.CONTROL_ZOOM_RATIO) : null;
            if ((ratio != null && (!Float.isFinite(ratio) || Math.abs(ratio - 1) > 0.001f)) ||
                    (sensor != null && crop != null && !crop.contains(sensor))) {
                rejectLens(client, "non-native field of view");
                return;
            }
        }
        Integer af = actual.get(CaptureResult.CONTROL_AF_STATE);
        if (af != null && (af == CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED ||
                af == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED)) {
            Float distance = actual.get(CaptureResult.LENS_FOCUS_DISTANCE);
            Integer calibration = cameraInfo.get(CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION);
            if (distance != null && calibration != null && Float.isFinite(distance) && distance >= 0 &&
                    calibration != CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED) {
                List<Lens> eligible = eligibleLenses(client, client.requestedFps);
                Lens before = CameraSelection.selectLens(eligible, client.requestedOptical, lens,
                        client.focusedDiopters, torchOn);
                client.focusedDiopters = distance;
                if (before != CameraSelection.selectLens(eligible, client.requestedOptical, lens, distance, torchOn))
                    scheduleLensChange();
            }
        }
        if (firstResult) {
            firstResult = false;
            Log.i("iDroidCamera", "native output " + (lens == null ? "baseline" : lens.id)
                    + " focal " + actual.get(CaptureResult.LENS_FOCAL_LENGTH)
                    + " crop " + actual.get(CaptureResult.SCALER_CROP_REGION)
                    + " sensor " + cameraInfo.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE)
                    + (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                        ? " ratio " + actual.get(CaptureResult.CONTROL_ZOOM_RATIO) : ""));
        }
    }

    private static Float resolveZoom(CameraCharacteristics info, Float baseZoom, Float guestZoom) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R || info == null) return baseZoom;
        android.util.Range<Float> range = info.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        if (range == null) return baseZoom;
        return CameraSelection.effectiveZoomRatio(baseZoom, guestZoom, range.getLower(), range.getUpper());
    }

    private static float sourceMaxGuestZoom(Source source) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R || source == null || source.info == null)
            return 1.0f;
        android.util.Range<Float> range = source.info.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        if (range == null) return 1.0f;
        return CameraSelection.maxGuestZoom(source.zoom, range.getLower(), range.getUpper());
    }

    private float rearMaxGuestZoom(Client owner) {
        if (owner != null && !owner.front && owner.maxGuestZoom > 0f) return owner.maxGuestZoom;
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return 1.0f;
        CameraManager manager = activity.getSystemService(CameraManager.class);
        if (manager == null) return 1.0f;
        try {
            boolean preferWide = Device.current(activity) == Device.PHONE
                    && activity.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(PREFER_WIDE, false);
            Request req = (owner != null && !owner.front && owner.wide) ? Request.WIDE
                    : preferWide ? Request.PREFER_WIDE : Request.BACK;
            Source source = sources(activity, manager, req, owner != null ? owner.sentCameraId : null).selected();
            float max = sourceMaxGuestZoom(source);
            if (owner != null && !owner.front && owner.maxGuestZoom <= 0f) owner.maxGuestZoom = max;
            return max;
        } catch (CameraAccessException | SecurityException e) {
            return 1.0f;
        }
    }

    private void resetZoomPeers() {
        List<LocalSocket> toClose;
        synchronized (this) {
            if (zoomPeers.isEmpty()) return;
            currentZoomEpoch = ++zoomEpoch;
            toClose = new ArrayList<>(zoomPeers);
        }
        for (LocalSocket zoomPeer : toClose) disconnect(zoomPeer);
    }

    private void setZoomRatio(float targetZoom, long peerEpoch) {
        synchronized (this) {
            if (closed || peerEpoch != zoomEpoch) return;
            pendingGuestZoom = targetZoom;
        }
        handler.removeCallbacks(applyZoomTask);
        handler.post(applyZoomTask);
    }

    private void applyPendingZoom() {
        Float requested = pendingGuestZoom;
        Client client = activeClient;
        if (requested == null || closed || paused || session == null || camera == null
                || reader == null || client == null || client != current || client.front) return;
        if (client.requestedOptical > 0) return;
        Float target = resolveZoom(cameraInfo, baseZoomRatio, requested);
        if (target == null) return;
        if (zoomRatio != null && Math.abs(zoomRatio - target) < 0.005f) return;
        zoomRatio = target;
        if (activeFlash != null) {
            client.userGuestZoom = requested;
            return;
        }
        try {
            session.setRepeatingRequest(request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface()),
                    previewCallback, handler);
            client.userGuestZoom = requested;
        } catch (CameraAccessException | IllegalStateException e) {
            client.userGuestZoom = requested;
            Log.w("iDroidCamera", "Failed to apply zoom " + target + ", recovering", e);
            releaseCamera();
            lose();
        }
    }

    private static int advertisedMaxFrameRate(Context context, Source source) {
        if (source == null || source.info == null) return 30;
        Size preview = previewSize(context, source.sizes);
        if (preview == null) preview = source.still;
        Size still = source.still;
        boolean separateStill = still != null && !still.equals(preview);
        boolean stillIsJpeg = separateStill && supportsSize(jpegSizes(source.info), still);
        return advertisedMaxFrameRate(context, source.info, preview, separateStill ? still : null, stillIsJpeg);
    }

    private static int advertisedMaxFrameRate(Context context, CameraCharacteristics info,
                                              Size preview, Size still, boolean stillIsJpeg) {
        if (info == null || preview == null) return 30;
        android.util.Range<Integer>[] ranges =
                info.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        if (ranges == null || ranges.length == 0) return 30;
        StreamConfigurationMap map =
                info.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        if (map == null) return 30;
        long minDur = map.getOutputMinFrameDuration(ImageFormat.YUV_420_888, preview);
        long pairedYuvStillDur = (still != null && !stillIsJpeg && !still.equals(preview))
                ? map.getOutputMinFrameDuration(ImageFormat.YUV_420_888, still) : 0L;
        int[] lowers = new int[ranges.length];
        int[] uppers = new int[ranges.length];
        for (int i = 0; i < ranges.length; i++) {
            lowers[i] = ranges[i].getLower();
            uppers[i] = ranges[i].getUpper();
        }
        return CameraSelection.advertisedMaxFrameRate(
                constrainedMemory(context), lowers, uppers, minDur, pairedYuvStillDur);
    }

    private android.util.Range<Integer> resolveFpsRange(CameraCharacteristics info, Size preview,
                                                        Size still, boolean stillIsJpeg, FpsRequest req) {
        if (info == null || preview == null || req == null || req.max != 60) return null;
        if (advertisedMaxFrameRate(activity, info, preview, still, stillIsJpeg) < 60) return null;
        android.util.Range<Integer>[] ranges =
                info.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        if (ranges == null || ranges.length == 0) return null;
        int[] lowers = new int[ranges.length];
        int[] uppers = new int[ranges.length];
        for (int i = 0; i < ranges.length; i++) {
            lowers[i] = ranges[i].getLower();
            uppers[i] = ranges[i].getUpper();
        }
        int idx = CameraSelection.selectFpsRangeIndex(lowers, uppers, req.min, req.max);
        return idx >= 0 ? ranges[idx] : null;
    }

    private void applyTargetFps(Client client) {
        if (closed || current != client || activeClient != client || paused
                || session == null || camera == null || reader == null)
            return;
        Size preview = new Size(reader.getWidth(), reader.getHeight());
        Size still = stillReader != null ? new Size(stillReader.getWidth(), stillReader.getHeight()) : null;
        FpsRequest req = client.requestedFps;
        android.util.Range<Integer> resolved = resolveFpsRange(cameraInfo, preview, still, stillReaderIsJpeg, req);
        if (client.requestedOptical > 0) {
            // A live YUV fallback may be slower than the preferred JPEG pair.
            if (client.selected != null && req != null && req.max == 60 && resolved == null)
                eligibleLenses(client, req).remove(client.selected);
            scheduleLensChange();
        }
        if (resolved == null ? targetFpsRange == null : resolved.equals(targetFpsRange)) return;
        targetFpsRange = resolved;
        Log.i("iDroidCamera", "Camera2 target FPS -> "
                + (resolved == null ? "default (<=30)" : resolved)
                + (req == null ? "" : " (requested " + req.min + "-" + req.max + ")"));
        // Remember the new range, but do not replace an active flash metering request.
        if (activeFlash != null) return;
        try {
            repeatPreview(client, false);
        } catch (CameraAccessException | IllegalStateException e) {
            Log.w("iDroidCamera", "Failed to apply target FPS " + resolved + ", recovering", e);
            releaseCamera();
            lose();
        }
    }

    private CaptureRequest request(int template, Surface target) throws CameraAccessException {
        return requestBuilder(template, target).build();
    }

    private CaptureRequest.Builder requestBuilder(int template, Surface target) throws CameraAccessException {
        return requestBuilder(template, target, CameraFlash.CMD_STILL_FLASH_OFF,
                CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    }

    private CaptureRequest request(int template, Surface target, int flashMode, int aePrecaptureTrigger)
            throws CameraAccessException {
        return requestBuilder(template, target, flashMode, aePrecaptureTrigger).build();
    }

    private CaptureRequest.Builder requestBuilder(int template, Surface target, int flashMode,
                                                  int aePrecaptureTrigger) throws CameraAccessException {
        CaptureRequest.Builder builder = camera.createCaptureRequest(template);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && cameraRotation != null)
            builder.set(CaptureRequest.SCALER_ROTATE_AND_CROP, cameraRotation);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && zoomRatio != null)
            builder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoomRatio);
        if (activeClient.requestedOptical > 0)
            builder.set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
                    CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_OFF);
        boolean highFps = template == CameraDevice.TEMPLATE_PREVIEW
                && targetFpsRange != null && targetFpsRange.getUpper() > 30;
        if (highFps) {
            builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, targetFpsRange);
        }
        if (highFps && supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO))
            builder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO);
        else if (supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE))
            builder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        boolean supportsAeOn = supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AE_MODE_ON);
        boolean supportsAeAutoFlash = supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AE_MODE_ON_AUTO_FLASH);
        boolean supportsAeAlwaysFlash = supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AE_MODE_ON_ALWAYS_FLASH);
        int aeMode = CameraFlash.resolveAeMode(flashMode, torchOn, cameraHasFlash,
                supportsAeOn, supportsAeAutoFlash, supportsAeAlwaysFlash);
        if (aeMode >= 0) builder.set(CaptureRequest.CONTROL_AE_MODE, aeMode);
        if (supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AWB_MODE_AUTO))
            builder.set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO);
        if (supportsMode(cameraInfo, CameraCharacteristics.LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
                CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE_ON))
            builder.set(CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE, CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE_ON);
        if (template == CameraDevice.TEMPLATE_STILL_CAPTURE) {
            if (stillReaderIsJpeg) {
                builder.set(CaptureRequest.JPEG_QUALITY, (byte) 97);
                builder.set(CaptureRequest.JPEG_ORIENTATION, 0);
            }
            if (supportsMode(cameraInfo, CameraCharacteristics.EDGE_AVAILABLE_EDGE_MODES, CaptureRequest.EDGE_MODE_HIGH_QUALITY))
                builder.set(CaptureRequest.EDGE_MODE, CaptureRequest.EDGE_MODE_HIGH_QUALITY);
            if (supportsMode(cameraInfo, CameraCharacteristics.NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                    CaptureRequest.NOISE_REDUCTION_MODE_HIGH_QUALITY))
                builder.set(CaptureRequest.NOISE_REDUCTION_MODE, CaptureRequest.NOISE_REDUCTION_MODE_HIGH_QUALITY);
        }
        int hwFlash = CameraFlash.resolveFlashMode(flashMode, template == CameraDevice.TEMPLATE_STILL_CAPTURE,
                torchOn, cameraHasFlash, supportsAeAlwaysFlash);
        builder.set(CaptureRequest.FLASH_MODE, hwFlash);
        if (aePrecaptureTrigger != CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE)
            builder.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER, aePrecaptureTrigger);
        applyMetering(activeClient, builder);
        builder.addTarget(target);
        return builder;
    }

    private void startPreview(Client client, Source source) {
        try {
            OutputStream out = client.socket.getOutputStream();
            // A display mode that changed meanwhile would choose other sizes than the guest has.
            Size still = client.sentStill != null ? client.sentStill : source.still;
            Size preview = client.sentPreview != null ? client.sentPreview : previewSize(activity, source.sizes);
            if (preview == null) preview = still;
            previewDowngraded = false;
            stillDowngradedToYuv = false;
            reader = makeReader(client, out, preview, 0);
            stillReaderIsJpeg = false;
            if (!still.equals(preview)) {
                boolean wantJpeg = client.selected == null && client.sentStillJpeg != null
                        ? client.sentStillJpeg
                        : supportsSize(jpegSizes(source.info), still);
                if (wantJpeg) {
                    stillReaderIsJpeg = true;
                    stillReader = makeJpegStillReader(client, out, still);
                } else {
                    stillReader = makeReader(client, out, still, 1);
                }
            }
            configureSessionOrRetry(client);
        } catch (IOException | CameraAccessException | IllegalStateException | IllegalArgumentException e) {
            Log.w("iDroidCamera", "Preview configuration failed", e);
            if (client.selected != null) {
                rejectLens(client, "preview configuration");
                return;
            }
            // The camera went while it was being set up, or the guest's end failed.
            if (e instanceof CameraAccessException || e instanceof IllegalStateException) lose();
            else disconnect(client.socket);
        }
    }

    private void configureSessionOrRetry(Client client) throws CameraAccessException, IOException {
        while (true) {
            try {
                configureSession(client);
                return;
            } catch (IllegalArgumentException e) {
                if (!stepDownConfiguration(client)) {
                    if (client.selected != null) {
                        rejectLens(client, "unsupported outputs");
                        return;
                    }
                    disconnect(client.socket);
                    return;
                }
            }
        }
    }

    private void configureSession(Client client) throws CameraAccessException {
        List<Surface> targets = new ArrayList<>();
        targets.add(reader.getSurface());
        if (stillReader != null) targets.add(stillReader.getSurface());
        final int opened = generation;
        CameraCaptureSession.StateCallback callback = new CameraCaptureSession.StateCallback() {
            @Override public void onConfigured(CameraCaptureSession configured) {
                if (opened != generation || current != client || closed || paused) {
                    configured.close();
                    return;
                }
                session = configured;
                try {
                    // Consume any zoom update that arrived while the capture session was configuring.
                    if (!client.front && client.requestedOptical == 0) {
                        Float guestZoom = pendingGuestZoom != null ? pendingGuestZoom : client.userGuestZoom;
                        Float resolved = resolveZoom(cameraInfo, baseZoomRatio, guestZoom);
                        if (resolved != null) {
                            zoomRatio = resolved;
                            if (guestZoom != null) client.userGuestZoom = guestZoom;
                        }
                    }
                    // Revalidate 60 fps support against the live camera and configured preview size,
                    // and consume any frame-rate update that arrived during configuration.
                    Size previewSize = new Size(reader.getWidth(), reader.getHeight());
                    Size pairedStill = stillReader != null ? new Size(stillReader.getWidth(), stillReader.getHeight()) : null;
                    client.supportsHighFps = advertisedMaxFrameRate(
                            activity, cameraInfo, previewSize, pairedStill, stillReaderIsJpeg) >= 60;
                    if (client.selected == null) client.baselineHighFps = client.supportsHighFps;
                    FpsRequest fps = client.requestedFps;
                    targetFpsRange = resolveFpsRange(cameraInfo, previewSize, pairedStill, stillReaderIsJpeg, fps);
                    // FPS may have changed during open, or a JPEG session
                    // may have stepped down to a slower paired YUV stream.
                    if (client.selected != null && fps != null && fps.max == 60 && targetFpsRange == null) {
                        eligibleLenses(client, fps);
                        restoreBaseline(client, "configured outputs cannot sustain 60 fps", true);
                        return;
                    }
                    ImageReader still = stillReader != null ? stillReader : reader;
                    boolean swap = copyRotation == 90 || copyRotation == 270;
                    ByteBuffer dimensions = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
                    for (ImageReader src : new ImageReader[]{reader, still})
                        dimensions.putInt(swap ? src.getHeight() : src.getWidth()).putInt(swap ? src.getWidth() : src.getHeight());
                    if (client.sentPreview == null) {
                        // The guest stream has one writer: the sender every frame and
                        // metadata packet already goes through. Written from here it could
                        // land inside a frame still queued from an earlier session.
                        final byte[] handshake = dimensions.array();
                        sender.post(() -> {
                            if (current != client || closed) return;
                            try {
                                client.socket.getOutputStream().write(handshake);
                            } catch (IOException e) {
                                disconnect(client.socket);
                            }
                        });
                        client.sentCameraId = camera.getId();
                        client.sentRotationSwap = swap;
                        client.sentPreview = new Size(reader.getWidth(), reader.getHeight());
                        client.sentStill = new Size(still.getWidth(), still.getHeight());
                        client.sentStillJpeg = stillReader != null && stillReaderIsJpeg;
                    } else if (stillReader != null && client.selected == null) {
                        client.sentStillJpeg = stillReaderIsJpeg;
                    }
                    torchOn = TorchLink.cameraConfigured(camera.getId(),
                            !client.front && (cameraHasFlash || client.baselineHasFlash), torch) && cameraHasFlash;
                    Log.i("iDroidCamera", "Camera2 " + camera.getId() + " preview " + reader.getWidth() + "x" +
                          reader.getHeight() + " still " + still.getWidth() + "x" + still.getHeight()
                          + (stillReaderIsJpeg ? " (JPEG)" : " (YUV)") + " copy rotation " + copyRotation
                          + (zoomRatio == null ? "" : " zoom " + zoomRatio)
                          + (targetFpsRange == null ? "" : " fps " + targetFpsRange)
                          + (torchOn ? " torch=on" : ""));
                    repeatPreview(client, client.point.hasPoint());
                    TorchLink.cameraTorchSet(torch, torchOn);
                    if (!client.pendingStillShots.isEmpty()) {
                        drainDeferredStillShots(client);
                    }
                    if (client.requestedOptical > 0) scheduleLensChange();
                } catch (CameraAccessException | IllegalStateException | IllegalArgumentException e) {
                    if (client.selected != null) rejectLens(client, "preview start");
                    else lose();
                }
            }
            @Override public void onConfigureFailed(CameraCaptureSession failed) {
                if (opened != generation || current != client || closed || paused) return;
                try {
                    if (!stepDownConfiguration(client)) {
                        if (client.selected != null) {
                            rejectLens(client, "session configuration");
                            return;
                        }
                        disconnect(client.socket);
                        return;
                    }
                    configureSessionOrRetry(client);
                }
                catch (IOException | CameraAccessException | IllegalStateException | IllegalArgumentException e) {
                    if (client.selected != null) rejectLens(client, "session retry");
                    else disconnect(client.socket);
                }
            }
        };
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && client.selected != null && !client.selected.standalone) {
            List<OutputConfiguration> outputs = new ArrayList<>();
            for (Surface surface : targets) {
                OutputConfiguration output = new OutputConfiguration(surface);
                output.setPhysicalCameraId(client.selected.id);
                outputs.add(output);
            }
            camera.createCaptureSessionByOutputConfigurations(outputs, callback, handler);
        } else {
            camera.createCaptureSession(targets, callback, handler);
        }
    }

    /**
     * Steps down to the next supported stream configuration before giving up high-resolution stills:
     *   1) display-bounded 1080p preview + high-res JPEG still
     *   2) display-bounded 1080p preview + high-res YUV still (original paired stream)
     *   3) preview-only
     * Step 2 is also permitted after the dimensions handshake because the still dimensions stay fixed.
     */
    private boolean stepDownConfiguration(Client client) throws IOException {
        if (client.sentPreview == null && activeSource != null) {
            OutputStream out = client.socket.getOutputStream();
            if (!previewDowngraded) {
                previewDowngraded = true;
                Size fallbackPreview = displayPreviewSize(activity, activeSource.sizes);
                if (fallbackPreview != null && (fallbackPreview.getWidth() != reader.getWidth()
                        || fallbackPreview.getHeight() != reader.getHeight())) {
                    reader.close();
                    reader = makeReader(client, out, fallbackPreview, 0);
                    return true;
                }
            }
        }
        if (stillReader != null && stillReaderIsJpeg && !stillDowngradedToYuv) {
            if (client.selected != null && !supportsSize(activeSource.sizes,
                    new Size(stillReader.getWidth(), stillReader.getHeight()))) return false;
            stillDowngradedToYuv = true;
            OutputStream out = client.socket.getOutputStream();
            Size stillSize = new Size(stillReader.getWidth(), stillReader.getHeight());
            stillReader.close();
            stillReaderIsJpeg = false;
            stillReader = makeReader(client, out, stillSize, 1);
            return true;
        }
        // A guest told of a larger still stream cannot take stills from the preview's.
        if (stillReader == null || (client.sentStill != null && !client.sentStill.equals(client.sentPreview)))
            return false;
        stillReader.close();
        stillReader = null;
        stillReaderIsJpeg = false;
        return true;
    }

    // The reader knows which camera produced the frame, even if a later
    // request has already started a switch. Serialize the acknowledgement
    // with that frame, after any images still queued from the old reader.
    private static void writeFrame(Client client, OutputStream out, byte[] frame, float optical)
            throws IOException {
        if (optical > 0 && client.sentOptical != optical) {
            out.write(ByteBuffer.allocate(5).order(ByteOrder.LITTLE_ENDIAN)
                    .put((byte)FRAME_TAG_OPTICAL_ZOOM).putFloat(optical).array());
            client.sentOptical = optical;
        }
        out.write(frame);
    }

    private ImageReader makeJpegStillReader(Client client, OutputStream out, Size size) {
        final float nativeZoom = client.selected == null ? 1 : client.selected.factor;
        int width = size.getWidth(), height = size.getHeight(), rotation = copyRotation;
        boolean swap = rotation == 90 || rotation == 270;
        int wireW = swap ? height : width;
        int wireH = swap ? width : height;
        final int readerGeneration = generation;
        ImageReader images = ImageReader.newInstance(width, height, ImageFormat.JPEG, 2);
        images.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
            private boolean busy;

            @Override public void onImageAvailable(ImageReader source) {
                if (current != client || source != stillReader || readerGeneration != generation) return;
                if (busy) return;
                Image next = source.acquireNextImage();
                if (next == null) return;
                client.submittedStills.pollFirst();
                float optical = client.requestedOptical > 0 ? nativeZoom : 0;
                byte[] jpeg;
                long ts;
                try (Image image = next) {
                    retries = errors = 0;
                    ts = image.getTimestamp();
                    ByteBuffer buf = image.getPlanes()[0].getBuffer();
                    jpeg = new byte[buf.remaining()];
                    buf.get(jpeg);
                }
                busy = true;
                client.inFlightJpegStills++;
                jpegDecoder.post(() -> {
                    // Once JPEG bytes are acquired, finish delivering them across pause/resume as long
                    // as this guest Client stays connected; only drop if the stream was closed or replaced.
                    if (current != client || closed) {
                        handler.post(() -> {
                            busy = false;
                            finishInFlightJpeg(client);
                        });
                        return;
                    }
                    byte[] frame = CameraJpeg.decodeToNv12Frame(jpeg, wireW, wireH, rotation, ts);
                    if (current != client || closed) {
                        handler.post(() -> {
                            busy = false;
                            finishInFlightJpeg(client);
                        });
                        return;
                    }
                    if (frame == null) {
                        Log.w("iDroidCamera", "Failed to decode Camera2 JPEG still (" + jpeg.length + " B)");
                        handler.post(() -> {
                            busy = false;
                            finishInFlightJpeg(client);
                            if (current == client && !closed) disconnect(client.socket);
                        });
                        return;
                    }
                    sender.post(() -> {
                        if (current == client && !closed) {
                            try {
                                writeFrame(client, out, frame, optical);
                                Log.i("iDroidCamera", "delivered Camera2 JPEG still " + wireW + "x" + wireH
                                        + " (" + (jpeg.length / 1024) + " KB)");
                            } catch (IOException e) {
                                disconnect(client.socket);
                            }
                        }
                        handler.post(() -> {
                            busy = false;
                            finishInFlightJpeg(client);
                            if (current == client && source == stillReader && readerGeneration == generation)
                                onImageAvailable(source);
                        });
                    });
                });
            }
        }, handler);
        return images;
    }

    private void finishInFlightJpeg(Client client) {
        if (client.inFlightJpegStills > 0) client.inFlightJpegStills--;
        if (client.inFlightJpegStills == 0 && client == activeClient && current == client
                && session != null && !client.pendingStillShots.isEmpty()) {
            drainDeferredStillShots(client);
        }
    }

    private void drainDeferredStillShots(Client client) {
        if (client.pendingStillShots.isEmpty() || current != client || activeClient != client || session == null)
            return;
        if (!stillReaderIsJpeg && client.inFlightJpegStills > 0) return;
        if (activeFlash != null) return;
        if (afTimeoutScheduled) return;
        preparePendingStill(client);
    }

    private ImageReader makeReader(Client client, OutputStream out, Size size, int tag) {
        final float nativeZoom = client.selected == null ? 1 : client.selected.factor;
        int width = size.getWidth(), height = size.getHeight(), rotation = copyRotation;
        int payload = 1 + Long.BYTES;
        byte[] frame = new byte[payload + width * height * 3 / 2];
        CameraYuv yuv = new CameraYuv(width, height, rotation);
        frame[0] = (byte) tag;
        ByteBuffer header = ByteBuffer.wrap(frame).order(ByteOrder.LITTLE_ENDIAN);
        final int readerGen = tag == 0 ? client.previewShots.readerGeneration() : 0;
        // acquireLatestImage needs two free slots in addition to the waiting preview.
        int maxImages = tag == 1 ? 2 : 3;
        ImageReader images = ImageReader.newInstance(width, height, ImageFormat.YUV_420_888, maxImages);
        images.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
            private final Runnable drain = () -> onImageAvailable(images);
            private boolean sending;
            private Image pending;
            private boolean shotAtAcquisition;
            private boolean pendingIsShot;

            @Override public void onImageAvailable(ImageReader source) {
                if (current != client || (source != reader && source != stillReader)) return;
                if (sending && tag == 1) return;
                if (tag == 1) {
                    Image next = source.acquireNextImage();
                    if (next == null) return;
                    client.submittedStills.pollFirst();
                    shotAtAcquisition = false;
                    send(source, next);
                    return;
                }
                // Drain in timestamp order while waiting for a flashed preview-only capture so a
                // later ordinary preview cannot skip over or replace the flashed frame.
                if (client.previewShots.deferUntilFlashTimestamp(drain)) return;
                boolean ordered = client.previewShots.awaitingFlash();
                for (;;) {
                    Image next = ordered ? source.acquireNextImage() : source.acquireLatestImage();
                    if (next == null) return;
                    if (waitingForLens) {
                        // Both a native capture result and a preview image
                        // must arrive before we commit any queued shutter.
                        if (firstResult) {
                            next.close();
                            return;
                        }
                        waitingForLens = false;
                        client.pendingLensValidation = false;
                        handler.removeCallbacks(lensTimeout);
                        if (!client.pendingStillShots.isEmpty())
                            handler.post(() -> drainDeferredStillShots(client));
                    }
                    int action = client.previewShots.onFrameAcquired(next.getTimestamp(), sending);
                    if (ordered && !client.previewShots.awaitingFlash()) {
                        handler.removeCallbacks(previewFlashTimeout);
                        client.retryingPreviewFlash = false;
                    }
                    if (action == CameraFlash.PreviewShotTracker.ACTION_DROP) {
                        next.close();
                        if (!ordered) return;
                        continue;
                    }
                    if (action == CameraFlash.PreviewShotTracker.ACTION_STORE_PREVIEW
                            || action == CameraFlash.PreviewShotTracker.ACTION_STORE_STILL) {
                        if (pending != null) pending.close();
                        pending = next;
                        pendingIsShot = action == CameraFlash.PreviewShotTracker.ACTION_STORE_STILL;
                        if (!ordered || pendingIsShot) return;
                        continue;
                    }
                    shotAtAcquisition = action == CameraFlash.PreviewShotTracker.ACTION_SEND_STILL;
                    send(source, next);
                    if (shotAtAcquisition && !client.pendingStillShots.isEmpty()
                            && !client.previewShots.isBusyForNextFlash()) {
                        drainDeferredStillShots(client);
                    }
                    return;
                }
            }

            private void send(ImageReader source, Image next) {
                try (Image image = next) {
                    retries = errors = 0;
                    header.putLong(1, image.getTimestamp());
                    Image.Plane[] planes = image.getPlanes();
                    Image.Plane y = planes[0], u = planes[1], v = planes[2];
                    yuv.copy(frame, payload,
                            y.getBuffer(), y.getRowStride(), y.getPixelStride(),
                            u.getBuffer(), u.getRowStride(), u.getPixelStride(),
                            v.getBuffer(), v.getRowStride(), v.getPixelStride());
                    if (tag == 0) {
                        frame[0] = (byte) (shotAtAcquisition ? 1 : 0);
                    }
                }
                sending = true;
                float optical = client.requestedOptical > 0 ? nativeZoom : 0;
                sender.post(() -> {
                    try { writeFrame(client, out, frame, optical); }
                    catch (IOException e) { disconnect(client.socket); }
                    handler.post(() -> {
                        sending = false;
                        if (tag == 1) {
                            onImageAvailable(source);
                            if (current == client && source == stillReader)
                                drainDeferredStillShots(client);
                        }
                        else if (pending != null) {
                            Image latest = pending;
                            boolean latestShot = pendingIsShot;
                            pending = null;
                            pendingIsShot = false;
                            if (current == client && source == reader) {
                                client.previewShots.clearPending(readerGen);
                                shotAtAcquisition = latestShot;
                                send(source, latest);
                                if (latestShot && !client.pendingStillShots.isEmpty()
                                        && !client.previewShots.isBusyForNextFlash())
                                    drainDeferredStillShots(client);
                            } else latest.close();
                        } else if (current == client && source == reader && client.previewShots.awaitingFlash()) {
                            onImageAvailable(source);
                        }
                    });
                });
            }
        }, handler);
        return images;
    }

    private boolean needsBaseline(Client client, StillShot shot) {
        return client.selected != null && (client.selected.factor > shot.optical
                || (client.baselineHasFlash && !cameraHasFlash
                    && (shot.flashMode == CameraFlash.CMD_STILL_FLASH_ON
                        || (shot.flashMode == CameraFlash.CMD_STILL_FLASH_AUTO
                            && client.baselineHasAutoFlash
                            && (lastAeState != CaptureResult.CONTROL_AE_STATE_CONVERGED
                                || lastSceneMeta == null || !lastSceneMeta.isConfirmedBright()))
                        || TorchLink.isCurrentCameraRequest(torch, true))));
    }

    private void captureStill(Client client, int flashMode) {
        if (current != client || closed) return;
        StillShot shot = new StillShot(flashMode, client.requestedOptical);
        client.pendingStillShots.addLast(shot);
        preparePendingStill(client);
    }

    private void preparePendingStill(Client client) {
        StillShot head = client.pendingStillShots.peekFirst();
        if (head == null || current != client || closed) return;
        if (activeClient != client || session == null) return;
        if (needsBaseline(client, head)) {
            scheduleLensChange();
            return;
        }
        if (waitingForLens || activeFlash != null || afTimeoutScheduled) return;
        if (client.inFlightJpegStills > 0) return;
        if (stillReader == null && client.previewShots.isBusyForNextFlash()) return;
        boolean flashNeeded = head.flashMode != CameraFlash.CMD_STILL_FLASH_OFF && !torchOn && cameraHasFlash;
        boolean afScanning = cameraHasAutoFocus && (lastAfState == CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN
                || lastAfState == CaptureResult.CONTROL_AF_STATE_ACTIVE_SCAN);
        if (afScanning && (stillReader != null || flashNeeded)) {
            afTimeoutScheduled = true;
            handler.postDelayed(afCaptureTimeout, 350);
            return;
        }
        firePendingAfCaptures();
    }

    private void firePendingAfCaptures() {
        handler.removeCallbacks(afCaptureTimeout);
        afTimeoutScheduled = false;
        Client client = activeClient;
        if (client == null || current != client || session == null || waitingForLens
                || client.pendingStillShots.isEmpty()) return;
        if (client.inFlightJpegStills > 0) return;
        // A synchronous capture failure can close the session and requeue the same shutter.
        while (session != null && activeClient == client && current == client
                && !client.pendingStillShots.isEmpty() && activeFlash == null) {
            // A lost buffer must not let a later image consume this shutter's
            // guest reservation. Wait for acquisition before submitting another.
            if (!client.submittedStills.isEmpty() || client.inFlightJpegStills > 0) break;
            if (stillReader == null && client.previewShots.isBusyForNextFlash()) break;
            if (needsBaseline(client, client.pendingStillShots.peekFirst())) {
                scheduleLensChange();
                break;
            }
            startStillCapture(client, client.pendingStillShots.removeFirst());
        }
    }

    private void startStillCapture(Client client, StillShot shot) {
        if (current != client || activeClient != client || session == null) return;
        int flashMode = shot.flashMode;
        boolean supportsAeAutoFlash = supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AE_MODE_ON_AUTO_FLASH);
        boolean supportsAeAlwaysFlash = supportsMode(cameraInfo, CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                CaptureRequest.CONTROL_AE_MODE_ON_ALWAYS_FLASH);
        // Only take the bright-scene Auto shortcut when live exposure metadata confirms bright light.
        boolean isDarkOrUnknown = lastSceneMeta == null || !lastSceneMeta.isConfirmedBright();
        if (CameraFlash.needsAePrecapture(flashMode, torchOn, cameraHasFlash,
                supportsAeAutoFlash, supportsAeAlwaysFlash, lastAeState, isDarkOrUnknown)) {
            beginAePrecapture(client, shot);
            return;
        }
        boolean previewStillRequest = !torchOn && cameraHasFlash
                && (flashMode == CameraFlash.CMD_STILL_FLASH_ON
                    || (flashMode == CameraFlash.CMD_STILL_FLASH_AUTO && supportsAeAutoFlash && isDarkOrUnknown));
        if (stillReader == null && !previewStillRequest) {
            client.retryingPreviewFlash = false;
            client.previewShots.requestPlainShot();
            return;
        }
        fireStillCapture(client, shot);
    }

    private void beginAePrecapture(Client client, StillShot shot) {
        if (current != client || activeClient != client || session == null || reader == null) return;
        activeFlash = shot;
        int flashMode = shot.flashMode;
        waitingForAePrecapture = true;
        precaptureTriggerFrame = -1;
        final CameraCaptureSession activeSession = session;
        try {
            session.setRepeatingRequest(
                    request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface(), flashMode,
                            CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE),
                    previewCallback, handler);
            CaptureRequest precapture = request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface(),
                    flashMode, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_START);
            session.capture(precapture, new CameraCaptureSession.CaptureCallback() {
                @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest req,
                                                         TotalCaptureResult result) {
                    if (s != session || s != activeSession || !waitingForAePrecapture) return;
                    precaptureTriggerFrame = result.getFrameNumber();
                    CaptureResult frame = activeCaptureResult(result);
                    Integer ae = frame == null ? null : frame.get(CaptureResult.CONTROL_AE_STATE);
                    if (ae != null) {
                        lastAeState = ae;
                        if (CameraFlash.isAePrecaptureDone(ae)) finishAePrecapture();
                    }
                }
                @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest req,
                                                      CaptureFailure failure) {
                    if (s == session && s == activeSession && waitingForAePrecapture)
                        finishAePrecapture();
                }
            }, handler);
            handler.removeCallbacks(aePrecaptureTimeout);
            handler.postDelayed(aePrecaptureTimeout, AE_PRECAPTURE_TIMEOUT_MS);
        } catch (CameraAccessException | IllegalStateException e) {
            if (stillReader == null) {
                recoverPreviewFlash();
                return;
            }
            retryStillCapture(client, shot, "AE precapture failed");
        }
    }

    private void finishAePrecapture() {
        handler.removeCallbacks(aePrecaptureTimeout);
        if (!waitingForAePrecapture) return;
        waitingForAePrecapture = false;
        precaptureTriggerFrame = -1;
        Client client = activeClient;
        StillShot shot = activeFlash;
        if (client == null || current != client || session == null) {
            activeFlash = null;
            return;
        }
        fireStillCapture(client, shot);
    }

    private void fireStillCapture(Client client, StillShot still) {
        if (current != client || activeClient != client || session == null) return;
        int flashMode = still.flashMode;
        Surface target = stillReader != null ? stillReader.getSurface() : reader != null ? reader.getSurface() : null;
        if (target == null) return;
        final boolean finishFlash = activeFlash != null;
        final boolean previewFlashShot = stillReader == null;
        final CameraCaptureSession activeSession = session;
        if (previewFlashShot) {
            client.previewFlash = still;
            client.previewShots.expectFlashShot(flashMode);
        } else {
            client.submittedStills.addLast(still);
        }
        try {
            if (flashMode != CameraFlash.CMD_STILL_FLASH_OFF)
                Log.i("iDroidCamera", "capturing still with flash=" + flashMode + " ae=" + lastAeState);
            CaptureRequest shot = request(CameraDevice.TEMPLATE_STILL_CAPTURE, target,
                    flashMode, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
            session.capture(shot, new CameraCaptureSession.CaptureCallback() {
                @Override public void onCaptureStarted(CameraCaptureSession s, CaptureRequest req,
                                                       long timestamp, long frameNumber) {
                    if (previewFlashShot && s == session && s == activeSession && current == client)
                        client.previewShots.setFlashTimestamp(timestamp);
                }
                @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest req,
                                                         TotalCaptureResult result) {
                    if (s == session && s == activeSession) logCapture("still", result);
                    if (finishFlash && s == session && s == activeSession)
                        finishFlashCapture(client);
                }
                @Override public void onCaptureFailed(CameraCaptureSession s, CaptureRequest req,
                                                      CaptureFailure failure) {
                    // A pause/loss is already closing this reader. Keep any
                    // unmatched reservation for releaseCamera to restore.
                    if (s != session || s != activeSession || current != client || paused || lost) return;
                    if (previewFlashShot) {
                        handler.removeCallbacks(previewFlashTimeout);
                        client.previewShots.cancelFlashShot();
                    }
                    if (finishFlash) finishFlashCapture(client);
                    disconnect(client.socket);
                }
                @Override public void onCaptureBufferLost(CameraCaptureSession s, CaptureRequest req,
                                                          Surface surface, long frameNumber) {
                    if (s != session || s != activeSession || current != client || paused || lost
                            || surface != target) return;
                    if (previewFlashShot) {
                        if (client.previewShots.awaitingFlash()) recoverPreviewFlash();
                    } else if (client.submittedStills.peekFirst() == still) {
                        retryStillCapture(client, still, "still buffer lost");
                    }
                }
            }, handler);
            if (previewFlashShot) handler.postDelayed(previewFlashTimeout, PREVIEW_FLASH_TIMEOUT_MS);
        } catch (CameraAccessException | IllegalStateException e) {
            activeFlash = null;
            if (previewFlashShot) {
                recoverPreviewFlash();
                return;
            }
            retryStillCapture(client, still, "still submission failed");
        }
    }

    private void retryStillCapture(Client client, StillShot shot, String reason) {
        // Count on the shutter: a healthy preview or an availability callback
        // must not give a permanently rejected photo an unlimited retry budget.
        if (++shot.failures >= 2) {
            Log.w("iDroidCamera", reason + " after camera restart; closing capture stream");
            disconnect(client.socket);
            return;
        }
        // releaseCamera restores either the submitted shot or the AE reservation
        // ahead of all newer shutters. The replacement reader cannot deliver old buffers.
        releaseCamera();
        lose();
    }

    private void recoverPreviewFlash() {
        Client client = activeClient;
        if (client == null || client != current
                || (!waitingForAePrecapture && !client.previewShots.awaitingFlash())) return;
        // Closing the reader restores the unmatched shutter at the front of the queue.
        // Try it once on a fresh session, even if ordinary previews reset the camera retry count.
        if (client.retryingPreviewFlash) {
            Log.w("iDroidCamera", "No matching preview still after camera restart");
            disconnect(client.socket);
            return;
        }
        client.retryingPreviewFlash = true;
        releaseCamera();
        lose();
    }

    private void finishFlashCapture(Client client) {
        activeFlash = null;
        if (session == null || reader == null || current != client || activeClient != client) return;
        // A torch change during precapture must wait for the repeating
        // request to resume before it can be reported to the guest.
        if (cameraHasFlash) torchOn = TorchLink.isCurrentCameraRequest(torch, true);
        if (deferredFocusRelease) {
            deferredFocusRelease = false;
            releaseFocus.run();
            if (!client.pendingStillShots.isEmpty()) drainDeferredStillShots(client);
            return;
        }
        try {
            session.setRepeatingRequest(
                    request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface()),
                    previewCallback, handler);
            TorchLink.cameraTorchSet(torch, torchOn);
        } catch (CameraAccessException | IllegalStateException e) {
            lose();
            return;
        }
        if (!client.pendingStillShots.isEmpty()) drainDeferredStillShots(client);
    }

    private void maybeSendSceneMeta(CaptureResult result) {
        Client client = activeClient;
        if (result == null) {
            lastSceneMeta = null;
            return;
        }
        if (client == null || current != client || closed || !client.sceneMetaEnabled
                || client.sentPreview == null || activeFlash != null || torchOn) return;
        boolean aeSettled = lastAeState == CaptureResult.CONTROL_AE_STATE_CONVERGED
                || lastAeState == CaptureResult.CONTROL_AE_STATE_LOCKED
                || lastAeState == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED;
        if (!aeSettled) {
            // Avoid overwriting persisted dark-scene metadata with un-converged AE frames
            // right after a Video preview -> record stream reopen. Allow fallback after 10
            // frames for HALs that always report AE_STATE_INACTIVE.
            if (++unstableAeFrames < 10) return;
        } else {
            unstableAeFrames = 0;
        }
        Long expNs = result.get(CaptureResult.SENSOR_EXPOSURE_TIME);
        Integer iso = result.get(CaptureResult.SENSOR_SENSITIVITY);
        Float aperture = result.get(CaptureResult.LENS_APERTURE);
        boolean prevDark = lastSceneMeta != null ? lastSceneMeta.isDark() : lastKnownDarkScene;
        CameraFlash.SceneMeta meta = CameraFlash.computeSceneMeta(
                expNs != null ? expNs : 0L,
                iso != null ? iso : 0,
                aperture != null ? aperture : cameraAperture,
                lastAeState,
                prevDark);
        lastSceneMeta = meta;
        lastKnownDarkScene = meta.isDark();
        framesSinceSceneMeta++;
        if (!CameraFlash.shouldSendSceneMeta(lastSentSceneMeta, meta, framesSinceSceneMeta)) return;
        lastSentSceneMeta = meta;
        framesSinceSceneMeta = 0;
        byte[] packet = CameraFlash.encodeSceneMeta(meta);
        sender.post(() -> {
            if (current != client || closed) return;
            try {
                client.socket.getOutputStream().write(packet);
            } catch (IOException e) {
                disconnect(client.socket);
            }
        });
    }

    private void setTorch(boolean on) {
        handler.post(() -> {
            if (activeClient == null || session == null) return;
            // The socket reader can accept a newer ON/OFF while this setter waits behind
            // onConfigured. Do not replay a request that the newer command already revoked.
            if (!TorchLink.isCurrentCameraRequest(torch, on)) return;
            if (activeClient.requestedOptical > 0) scheduleLensChange();
            if (on && !cameraHasFlash) {
                TorchLink.cameraTorchSet(torch, false);
                return;
            }
            if (activeFlash != null) return;
            if (torchOn != on) {
                torchOn = on;
                try {
                    session.setRepeatingRequest(request(CameraDevice.TEMPLATE_PREVIEW, reader.getSurface()), previewCallback, handler);
                } catch (CameraAccessException | IllegalStateException e) {
                    releaseCamera();  // or the reopening would undo a later request
                    lose();
                    return;
                }
            }
            TorchLink.cameraTorchSet(torch, torchOn);
        });
    }

    /** Camera handler only. The camera is gone or was not to be had: ask again shortly, and
     *  whenever Android says it is free. */
    private void lose() {
        lost = true;
        handler.removeCallbacks(retry);
        if (retries < LIMIT) handler.postDelayed(retry, 500L << retries++);
    }

    private void recover() {
        Client client = current;
        if (lost && !paused && !closed && client != null && errors < LIMIT) open(client);
    }

    private void releaseCameraIf(Client owner) {
        if (activeClient == owner || torchHandoffClient == owner) releaseCamera();
    }

    private void releaseCamera() {
        releaseCamera(false);
    }

    private void releaseCamera(boolean torchHandoff) {
        if (torchHandoff && activeClient != null) torchHandoffClient = activeClient;
        generation++;
        handler.removeCallbacks(releaseFocus);
        deferredFocusRelease = false;
        if (activeClient != null) activeClient.scanning = false;
        handler.removeCallbacks(afCaptureTimeout);
        afTimeoutScheduled = false;
        lastAfState = CaptureResult.CONTROL_AF_STATE_INACTIVE;
        handler.removeCallbacks(applyZoomTask);
        handler.removeCallbacks(changeLens);
        handler.removeCallbacks(lensTimeout);
        lensChangeQueued = false;
        waitingForLens = false;
        lastFocusLogMs = 0;
        lastLoggedAf = -1;
        lastPhysicalId = null;
        handler.removeCallbacks(aePrecaptureTimeout);
        handler.removeCallbacks(previewFlashTimeout);
        if (waitingForAePrecapture && activeFlash != null
                && activeClient != null && activeClient == current && !closed) {
            // Return an unsubmitted flash shutter to the surviving client in FIFO order.
            activeClient.pendingStillShots.addFirst(activeFlash);
        }
        activeFlash = null;
        waitingForAePrecapture = false;
        precaptureTriggerFrame = -1;
        lastAeState = CaptureResult.CONTROL_AE_STATE_INACTIVE;
        lastSceneMeta = null;
        lastSentSceneMeta = null;
        framesSinceSceneMeta = 0;
        unstableAeFrames = 0;
        if (activeClient != null) {
            boolean survives = activeClient == current && !closed;
            int restoredFlash = activeClient.previewShots.onReaderClosed(survives);
            if (restoredFlash != 0) activeClient.pendingStillShots.addFirst(activeClient.previewFlash);
            activeClient.previewFlash = null;
            // The guest consumes zoom snapshots in reply order. Preserve
            // every shutter still waiting for its image, before later ones.
            if (survives) {
                while (!activeClient.submittedStills.isEmpty())
                    activeClient.pendingStillShots.addFirst(activeClient.submittedStills.removeLast());
            }
        }
        activeClient = null;
        activeSource = null;
        baseZoomRatio = null;
        targetFpsRange = null;
        torchOn = false;
        if (session != null) { session.close(); session = null; }
        if (camera != null) { camera.close(); camera = null; }
        // An intentional lens handoff keeps the same torch command owner.
        // Publishing a temporary OFF would clear the guest's requested level.
        // Failure, cancellation and normal close still release ownership.
        if (!torchHandoff) {
            TorchLink.cameraClosed(torch);
            torchHandoffClient = null;
        }
        cameraInfo = null;
        cameraHasAutoFocus = false;
        cameraHasFlash = false;
        stillReaderIsJpeg = false;
        previewDowngraded = false;
        stillDowngradedToYuv = false;
        if (reader != null) { reader.close(); reader = null; }
        if (stillReader != null) { stillReader.close(); stillReader = null; }
    }

    private static void disconnect(LocalSocket peer) {
        try { peer.shutdownInput(); } catch (IOException ignored) {}
        try { peer.shutdownOutput(); } catch (IOException ignored) {}
    }

    private static void shutdown(LocalSocket socket) {
        if (socket == null) return;
        FileDescriptor fd = socket.getFileDescriptor();
        if (fd != null) {
            try { Os.shutdown(fd, OsConstants.SHUT_RDWR); } catch (ErrnoException ignored) {}
        }
    }

    /** The activity is out of sight: let Android's camera go, but keep the guest's connection.
     *  iOS does not reconnect a stream that is cut, and its preview stayed frozen. */
    void pause() {
        paused = true;
        Log.i("iDroidCamera", "paused, " + (current != null ? "iOS connected" : "no stream"));
        releaseNow();
    }

    void resume() {
        if (!paused && !lost) return;
        paused = false;
        lost = false;
        retries = errors = 0;
        Client client = current;
        Log.i("iDroidCamera", "resumed, " + (client != null ? "iOS connected" : "no stream"));
        if (client != null) startWhenAllowed(client);
    }

    private void releaseNow() {
        if (Thread.currentThread() == thread) {
            releaseCamera();
        } else {
            CountDownLatch released = new CountDownLatch(1);
            if (handler.post(() -> {
                try { releaseCamera(); }
                finally { released.countDown(); }
            })) {
                try { released.await(1, TimeUnit.SECONDS); }
                catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            }
        }
    }

    @Override public void close() {
        Client peer;
        synchronized (this) {
            if (closed) return;
            closed = true;
            peer = current;
            current = null;
            for (LocalSocket encoder : encoders) disconnect(encoder);
            for (LocalSocket zoomPeer : zoomPeers) disconnect(zoomPeer);
            shutdown(bound);  // wake accept(); the listener thread owns the descriptors
            bound = null;
            notifyAll();
        }
        if (peer != null) disconnect(peer.socket);
        CameraManager manager = activity.getSystemService(CameraManager.class);
        if (manager != null) manager.unregisterAvailabilityCallback(availability);
        releaseNow();
        thread.quitSafely();
        socketThread.quitSafely();
        jpegThread.quitSafely();
    }
}
