// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.database.ContentObserver;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.provider.Settings;
import android.view.Choreographer;
import android.view.Display;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.VelocityTracker;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.Window;
import android.view.WindowManager;
import android.widget.FrameLayout;

import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.util.Collections;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * The phone's front: the panel showing what iOS presents, fitted to this screen or centered
 * at its native size in pixel-perfect mode. Touches go to the digitizer; one
 * beside the panel, where the shapes differ, enters it at its edge, and a finger coming in
 * over the rim of this screen is at the panel's edge (how iOS tells edge swipes such as
 * the one that goes Home). If iOS turns the panel off, a touch is the side button.
 *
 * While iOS is not there the panel shows the boot animation instead. It starts when iOS
 * has been missing for a moment (so not when the app comes back to a running system), plays
 * its story once and holds its last picture, and stays until iOS's Home Screen is up, so
 * iOS's own boot screen (the Apple logo) never shows; then the panel fades in over it. A touch
 * then cuts the story short.
 *
 * When the Home Screen is up: iOS says it has finished starting (onReady), and the Apple logo
 * still stands, still, for a second or so. Then iOS takes it away, moving: the frames that
 * come after the word are that, and when they stop (or after a while, if the Home Screen
 * keeps moving) the Home Screen is there.
 *
 * Where Settings asks for the guest's Lock Screen (LockScreen, off by default), leaving
 * locks iOS and coming back wakes it to its Cover Sheet: the side button is pressed and
 * the press reconciled against the panel's power reports (lockGuest/wakeGuest).
 */
final class PanelView extends SurfaceView implements SurfaceHolder.Callback, PanelLink.Listener, MouseState.Output {
    /**
     * The rate to ask for with saver off: the guest's own, as it reports it
     * (onPower). Never raised above it (see saverObserver).
     */
    private volatile int requestedHz;
    private volatile boolean saverOn;  // saver as last applied; any thread
    // Battery saver changes, as Settings.Global's low_power: on, this panel's rate
    // requests cap at 60 Hz; off, they go back to the guest's own rate. The guest's
    // beat cannot move (kernel/main.cpp baked --refresh into its environment at
    // boot, at the capped peak whether saver was on or not), only these requests.
    // A CPU guest beats at ikernel's 60 Hz default (no --refresh is passed where
    // the GPU's host did not start), so going back to its reported rate, never to
    // the peak, keeps its requests at its own rate after saver leaves.
    private final ContentObserver saverObserver = new ContentObserver(new Handler(Looper.getMainLooper())) {
        @Override
        public void onChange(boolean selfChange, Uri uri) {
            boolean saver = saverOnNow();
            if (saver == saverOn) return;
            saverOn = saver;
            applyRate(effectiveHz(saver));
        }
    };
    private final float defaultAspect;
    /**
     * A watch: its panel is small, as a watch's is, with round corners, in a case (WatchCase).
     * It is drawn a whole number of times its own pixels, the most that leaves WATCH_FILL of
     * this screen's width to it (the case and the crown take the rest): twice on a phone, so
     * every watch is about as large as the largest is in the hand, and sharp.
     */
    private final TvRemote remote;
    private int tvHoldStage;
    private int tvPendingReleaseKey;
    private final Runnable tvHold = this::fireTvHold;
    private final Runnable tvTapRelease = this::flushTvTapRelease;
    private final boolean homeView;
    private final boolean watch;
    private final boolean mac;
    private final VisionPointer vision;
    private int visionFinger = -1;
    private boolean visionReading;  // guarded by lock, cleared by a manual pinch
    private volatile boolean visionSceneStarted;
    private volatile boolean visionCold;
    private View visionHint;
    private long visionFirstFrame, visionChromeAt;
    private final Runnable visionCheck = this::checkVisionScene;
    /** What the pen means here: an Apple Pencil on an iPad, a mouse on an iPhone or a Mac (PenState). */
    private final PenState pen;
    /** pen.mouse() and pen.pencil(), read on every sample. */
    private final boolean penMouse;
    private final boolean pencil;
    private static final float WATCH_FILL = 0.70f;
    static final float WATCH_CORNER = 0.2f;
    private volatile float pixelScale;  // this screen's pixels for one of the panel's
    private final SharedPreferences phoneDisplayPrefs;
    private volatile boolean pixelPerfect;
    private volatile boolean aboveNavigationBar;
    private boolean nativeSizeLayout;  // guarded by lock, with screen
    private final SharedPreferences.OnSharedPreferenceChangeListener phoneDisplayChanged = (prefs, key) -> {
        if (key == null || PhoneDisplay.PIXEL_PERFECT.equals(key)) refreshPixelPerfect(prefs);
    };
    /**
     * On iPad and HomeView, two fingers magnify and pan the Android view.
     * The guest keeps its resolution. The corner button passes two-finger gestures
     * through to the guest at the current magnification. The TV remote uses one
     * finger, so two fingers always control the view without a toggle.
     */
    private final ZoomButton zoomButton;  // iPad and HomeView
    private static final float ZOOM_MOST = 4f, ZOOM_BUTTON_DP = 44f, ZOOM_BUTTON_MARGIN_DP = 14f;
    static final String PAD_ZOOM = "pad_zoom_panel";  // panel prefs: two fingers zoom the view, not iPadOS
    private boolean zoomTakes = true;  // main thread: two fingers are the view's, not the guest's
    private float zoom = 1f;           // guarded by lock
    private float zoomX = 0.5f, zoomY = 0.5f;  // guarded by lock: the point of the panel (0..1) at the view's middle
    private boolean zooming;          // main thread: the gesture under way is the view's
    private final TvRemote.ZoomArbitrator tvZoom = new TvRemote.ZoomArbitrator();
    private float zoomFrom, zoomSpan, zoomAtX, zoomAtY;  // main thread: the panel point between the fingers
    private final TvRemote.PhysicalKeys tvPhysicalKeys = new TvRemote.PhysicalKeys();
    private Runnable onLayout;
    private final android.graphics.Path outline = new android.graphics.Path();  // guarded by lock
    /**
     * A watch seen from an angle (WatchCase turns it): the picture is drawn through this, and a
     * touch comes back through its inverse. Guarded by lock; `posed` false: seen from the front.
     */
    private final android.graphics.Matrix pose = new android.graphics.Matrix(), poseBack = new android.graphics.Matrix();
    private boolean posed, away;  // away: its back is to the eye, and nothing of it shows
    // Only WatchCase calls pose(). Until then input need not take the native display lock.
    private volatile boolean hasPoseSource;
    /** How near the top or bottom edge, in mm of this screen's glass, a finger comes down to be taken for one coming in over it. */
    private static final float RIM_MM = 5f;
    /** Finger slot table and synthetic back-swipe state machine. Main thread. */
    private final TouchSlots slots = new TouchSlots() {
        @Override void backTouch(int finger, int phase, float u, float v) {
            sendBackTouch(finger, phase, u, v);
        }
        @Override void cancelFinger(long nanos, int finger, float x, float y) {
            if (!rim.cancel(finger))
                link.touch(nanos, finger, PanelLink.CANCEL, x, y, touchMode != MacTouchMode.TOUCHSCREEN);
        }
        @Override void scheduleBackStep(long delayMs) {
            removeCallbacks(this);
            if (delayMs > 0) postDelayed(this, delayMs);
        }
    };
    /** A finger down in a rim's band: a swipe in over the edge or a tap where it is (RimTouch, #2525). Main thread. */
    private final RimTouch rim = new RimTouch() {
        @Override void down(int finger, long nanos, float x, float y) {
            if (slots.active(finger)) send(nanos, finger, PanelLink.DOWN, x, y);  // not let go since
        }
        @Override void delay(boolean start) {
            removeCallbacks(this);
            if (start) postDelayed(this, HOLD_MS);
        }
    };
    /** Android caps system back-gesture exclusion to 200 dp vertically per edge. */
    private static final float GESTURE_EXCLUSION_HEIGHT_DP = 200f;
    private static final float GESTURE_EXCLUSION_WIDTH_DP = 48f;
    private static final long SPLASH_AFTER_MS = 300, SPLASH_FADE_MS = 500;
    /** How wide the robot is, of the panel. */
    private static final float SPLASH_WIDTH = 0.22f;
    /** How long iOS may take to say it is ready, once there (the first boot of a Data volume takes minutes). */
    private static final long READY_AT_LATEST_MS = 120_000;
    /** A watch's system has nothing of ours in it to say so: it is taken to be up this long after it is there. */
    private static final long WATCH_READY_MS = 45_000;
    /** macOS fades in as soon as WindowServer draws its first frame, or after this fallback. */
    private static final long MAC_READY_MS = 12_000;
    private final long readyAtLatest;
    /**
     * After iOS's word: frames that stop for QUIET_MS have taken the Apple logo away; ones that
     * keep coming have after MOVING_MS; with none at all it is gone NO_FRAMES_MS after the word.
     */
    private static final long QUIET_MS = 300, MOVING_MS = 1500, NO_FRAMES_MS = 3000;

    private final Object lock = new Object();
    private int layerEpoch;            // guarded by lock: a GPU handoff retires a pending bitmap copy
    private Bitmap frame;              // guarded by lock
    private final Matrix frameMatrix = new Matrix();
    private boolean portraitLocked;   // UI thread
    private int quarterTurns;          // guarded by lock: 0=portrait, 1=90deg CCW, 2=180deg, 3=90deg CW
    private boolean surfaceReady;      // guarded by lock
    private SurfaceHolder externalHolder;  // guarded by lock; the external display macOS or tvOS is on
    private int externalWidth, externalHeight;  // guarded by lock
    private int surfaceWidth, surfaceHeight;  // guarded by lock
    private int layoutWidth, layoutHeight;  // guarded by lock
    private boolean surfaceCleared;    // guarded by lock
    private int settleFrames;          // guarded by lock; frames a resized surface is still redrawn on
    private boolean settleRetried;     // guarded by lock; one retry if the last clear failed
    private boolean trackpadDrawn;     // guarded by lock
    private volatile boolean panelOn = true;
    private BootStats stats;
    private final ColorTransform color = new ColorTransform();
    private long linkBaseline;

    void observe(PanelLink source, BootStats boot, boolean fresh) {
        boolean resetOrientation = false;
        synchronized (lock) {
            if (link != source) return;
            if (fresh || stats != boot) {
                bootShown = false;
                if (vision != null) {
                    visionSceneStarted = false;
                    visionCold = fresh;
                }
                post(this::keepMoving);
            }
            if (stats != boot) color.set(null);
            stats = boot;
            linkBaseline = linkFrames;
            if (boot != null && !fresh) {
                boot.resume(android.os.SystemClock.elapsedRealtime(), DisplayLink.frames());
                if (orientationSyncedBoot == boot) orientationSynced = true;
            } else if (fresh) {
                orientationSynced = false;
                orientationSyncedBoot = null;
                orientationResyncPosted = false;
                orientationResyncGen++;
                readyStamp = 0;
                resetOrientation = true;
            }
        }
        if (resetOrientation) removeCallbacks(orientationResync);
        // Keep the last guest level across reconnects to the same boot. A replacement
        // BootStats is a new guest: drop the cached level even when this observation is
        // not marked fresh. A retired link can skip the first fresh observe, and the
        // next start then passes fresh=false while Kernel.stats is already the new boot.
        post(() -> {
            synchronized (lock) {
                if (link != source) return;
            }
            if (guestBrightnessBoot == boot) return;
            guestBrightnessBoot = boot;
            guestBrightness = -1;
            if (getContext() instanceof Activity) applyBrightness((Activity) getContext());
        });
    }

    void sampleFrames() {
        // The diagnostics window may be on a different display or running at a
        // different rate. Record the panel's rate alongside the frame sample.
        Display display = getDisplay();
        int hz = display == null ? 0 : Math.round(display.getRefreshRate());
        synchronized (lock) {
            if (stats != null && stats == Kernel.stats && !stats.ended())
                stats.sample(android.os.SystemClock.elapsedRealtime(), DisplayLink.frames() + linkFrames - linkBaseline,
                        externalHolder == null ? hz : 0);
        }
    }

    private boolean connected;
    private ReadyRedraw readyRedraw;   // guarded by lock: only the current connection's fallback
    private boolean ready;             // guarded by lock; iOS said its Home Screen is up
    private long connectedAt;          // guarded by lock
    // Guarded by lock: the frames after iOS's word, how many there were then, how many were last
    // seen and when, and when the first after it came (0: none yet).
    private long readyAt, framesAtReady, framesSeen, lastFrameAt, firstFrameAt;
    private long linkFrames;           // guarded by lock: the ones the link brought
    // The host pictures' size the rectangle was made for (0 where it is not made for them: the
    // link's frames, a watch, no link). Main thread's; the link's reads it and posts back.
    private volatile long laidOutSize;
    private final RectF screen = new RectF();
    private int exclusionWidth, exclusionHeight;  // main thread: last bounds sent to gesture exclusion
    private int exclusionLeftW, exclusionRightW;
    private boolean exclusionRightEdge;
    private float exclusionDensity;
    private boolean exclusionActive;   // main thread: whether non-empty exclusion rects are applied
    private final AtomicBoolean controlsRefreshQueued = new AtomicBoolean();
    private final Runnable controlsRefresh = () -> {
        controlsRefreshQueued.set(false);
        updateControls();
    };
    private final Paint bitmapPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private Bitmap cursorBitmap;  // guarded by lock (CPU fallback)
    private byte[] cursorRgba;    // guarded by lock
    private int cursorImgW, cursorImgH;  // guarded by lock
    private int cursorX, cursorY, cursorW, cursorH, cursorPanelW, cursorPanelH;  // guarded by lock
    private boolean cursorVisible;  // guarded by lock
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final SharedPreferences macTouchPrefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener macTouchChanged = (prefs, key) -> {
        if (MacTouchMode.changed(key)) refreshMacTouchMode();
    };
    /** iPad only: the "panel" prefs, so Settings' Panel zoom switch reaches a live view. */
    private final SharedPreferences padZoomPrefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener padZoomChanged = (prefs, key) -> {
        if (key == null || PAD_ZOOM.equals(key)) {
            boolean takes = prefs.getBoolean(PAD_ZOOM, true);
            // Apply on the main thread: zoomTakes is read and written there by the gesture.
            post(() -> applyZoomTakes(takes));
        }
    };
    private MacTouchMode touchMode;     // main thread: mode of the live contacts
    private final MacMenuBar menuBar;
    private final MacTouchMouse touchMouse;
    /** Active stylus contact forwarded to the current link, and its last normalized position. */
    private int stylusPointerId = -1;
    private float stylusX, stylusY;
    private boolean mouseHasLast;
    private final float[] mousePosition = new float[2];
    private float mouseLastX, mouseLastY;
    private int mouseButtons;
    private boolean mouseSplashPress;  // a press the splash took: none of it goes to the desktop
    private volatile boolean naturalScroll;
    /**
     * The GPU layer's count of frames when this boot began (clearFailure): a frame since then is
     * this boot's own, and the layer shows the panel. The count is the process's and never goes
     * back, so a boot whose window server draws on the processor is not taken for the one before.
     */
    private static volatile long layerFramesAtBoot;
    private boolean waking;            // main thread: the touch under way is the side button
    private boolean wakingPressed;     // main thread: that touch pressed it (not an automatic wake)
    private volatile String status = "", statusDetail = "";  // none for an ordinary boot
    private volatile boolean failed;  // the boot ended: the word and its reason are the screen, and the layer is hidden
    private final Object drawLock = new Object();  // one drawing at a time: the link's thread, the main one, a boot's
    private PanelLink link;
    /** Direct contacts from a touchscreen on the presentation display, separate from the phone trackpad. */
    private final ExternalTouch externalTouch = new ExternalTouch();
    private final ExternalTouch.Sink externalTouchSink = (nanos, finger, phase, x, y) -> {
        PanelLink target = link;
        if (target != null) target.touch(nanos, finger, phase, x, y, false);
    };
    private float externalTouchX, externalTouchY;

    private final BootAnimation animation = new BootAnimation();
    private boolean bootShown;  // guarded by lock; once per iOS boot, even across panel loss
    private long downSince = SystemClock.uptimeMillis();  // guarded by lock; when iOS was last seen missing
    private long splashStart;          // guarded by lock; when the animation began, 0 while it is not shown
    private long splashFade;           // guarded by lock; when it began to fade into the picture, or 0
    private boolean orientationSynced; // guarded by lock; resynced orientation once Home Screen appeared
    private static volatile BootStats orientationSyncedBoot;  // boot whose first Home Screen resync ran
    private boolean orientationResyncPosted;  // guarded by lock; orientationResync is yet to run
    private int orientationResyncGen;     // guarded by lock
    private volatile Runnable onOrientationResynced;  // told on the main thread after orientationResync
    private long readyStamp;           // guarded by lock; last observed home-ready lastModified()
    private final Runnable orientationResync = () -> {
        PanelLink target;
        int gen;
        synchronized (lock) {
            target = link;
            gen = orientationResyncGen;
        }
        syncRotation();
        if (target == null) {
            Runnable told;
            synchronized (lock) {
                if (gen != orientationResyncGen) return;
                orientationResyncPosted = false;
                told = onOrientationResynced;
            }
            if (told != null) told.run();
            return;
        }
        target.resyncOrientation(() -> {
            post(() -> {
                Runnable cur;
                synchronized (lock) {
                    if (link != target || gen != orientationResyncGen) return;
                    orientationResyncPosted = false;
                    cur = onOrientationResynced;
                }
                if (cur != null) cur.run();
            });
        });
    };
    private boolean ticking;           // main thread: a frame callback is pending
    // Before Android 14 the GPU's layer takes the scale of the surface's buffer (DisplayLink.surface).
    private static final int SETTLE_FRAMES = Build.VERSION.SDK_INT < 34 ? 2 : 1;
    private final Runnable settle = this::settleSurface;

    private final Choreographer.FrameCallback tick = nanos -> {
        ticking = false;
        draw();
        keepMoving();
    };

    PanelView(Context context) {
        super(context);
        Device device = Device.current(context);
        watch = device == Device.WATCH;
        homeView = device == Device.HOMEVIEW;
        mac = device == Device.MAC;
        vision = device == Device.VISION ? new VisionPointer(new VisionPointer.Output() {
            @Override public void send(int phase, float x, float y) {
                PanelLink target = link;
                if (target != null)
                    target.touch(SystemClock.uptimeMillis() * 1_000_000L, 0, phase, x, y, false);
            }
            @Override public void after(long ms, Runnable action) {
                postDelayed(action, ms);
            }
        }) : null;
        // The iPad takes an Apple Pencil; the iPhone and the Mac take none, so a mouse.
        pen = new PenState(device == Device.PAD ? PenState.Target.PENCIL
                : device == Device.PHONE || mac ? PenState.Target.MOUSE : PenState.Target.NONE);
        penMouse = pen.mouse();
        pencil = pen.pencil();
        // The panel takes focus to capture a mouse; with a keyboard attached Android would ring
        // it with its default focus highlight, a line around iOS's picture.
        if (Build.VERSION.SDK_INT >= 26) setDefaultFocusHighlightEnabled(false);
        int slop = ViewConfiguration.get(context).getScaledTouchSlop();
        remote = device == Device.TV
                ? new TvRemote(slop, TvRemote.SURFACE_DP * getResources().getDisplayMetrics().density) : null;
        menuBar = mac ? new MacMenuBar(device.home(context), slop, this::sendDirect) : null;
        touchMouse = mac ? new MacTouchMouse(slop, this::sendContacts) : null;
        phoneDisplayPrefs = device == Device.PHONE
                ? context.getSharedPreferences(PhoneDisplay.PREFS, Context.MODE_PRIVATE) : null;
        macTouchPrefs = mac ? context.getSharedPreferences("panel", Context.MODE_PRIVATE) : null;
        padZoomPrefs = device == Device.PAD ? context.getSharedPreferences("panel", Context.MODE_PRIVATE) : null;
        if (mac) {
            setPointerIcon(PointerIcon.getSystemIcon(context, PointerIcon.TYPE_NULL));
            naturalScroll = MacDesktop.effectiveNaturalScroll(MacDesktopPrefs.load(context));
            int[] geom = Device.macPanelGeometry(context);
            defaultAspect = (float) geom[0] / geom[1];
        } else {
            defaultAspect = device.aspect;
        }
        readyAtLatest = watch ? WATCH_READY_MS : mac ? MAC_READY_MS : READY_AT_LATEST_MS;
        saverOn = saverOnNow();
        zoomButton = device == Device.PAD || homeView ? new ZoomButton(context) : null;
        if (device.ios()) setPointerIcon(android.view.PointerIcon.getSystemIcon(context, android.view.PointerIcon.TYPE_NULL));
        if (padZoomPrefs != null)
            zoomTakes = padZoomPrefs.getBoolean(PAD_ZOOM, true);
        if (zoomButton != null && !zoomTakes)
            zoomButton.setContentDescription(context.getString(R.string.pad_zoom_panel));
        getHolder().addCallback(this);
        textPaint.setColor(Color.LTGRAY);
        textPaint.setTextAlign(Paint.Align.CENTER);
        touchMode = currentTouchMode();
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (phoneDisplayPrefs != null) {
            phoneDisplayPrefs.registerOnSharedPreferenceChangeListener(phoneDisplayChanged);
            refreshPixelPerfect(phoneDisplayPrefs);
        }
        if (macTouchPrefs != null) {
            macTouchPrefs.registerOnSharedPreferenceChangeListener(macTouchChanged);
            refreshMacTouchMode();
        }
        if (padZoomPrefs != null)
            padZoomPrefs.registerOnSharedPreferenceChangeListener(padZoomChanged);
        getContext().getContentResolver().registerContentObserver(
                Settings.Global.getUriFor("low_power"), false, saverObserver);
        refreshDesktop();
        if (requestedHz > 0) applyRateNow();
    }

    @Override
    protected void onDetachedFromWindow() {
        removeCallbacks(visionCheck);
        dismissVisionHint();
        if (remote != null) cancelTvRemote(true);
        cancelContacts(SystemClock.uptimeMillis() * 1000000L, true);
        if (phoneDisplayPrefs != null) {
            phoneDisplayPrefs.unregisterOnSharedPreferenceChangeListener(phoneDisplayChanged);
        }
        if (macTouchPrefs != null) macTouchPrefs.unregisterOnSharedPreferenceChangeListener(macTouchChanged);
        if (padZoomPrefs != null) padZoomPrefs.unregisterOnSharedPreferenceChangeListener(padZoomChanged);
        getContext().getContentResolver().unregisterContentObserver(saverObserver);
        super.onDetachedFromWindow();
    }

    /** What the screen says while there is no picture. */
    void setStatus(String line, String detail) {
        status = line;
        statusDetail = detail;
        draw();
    }

    /** iOS did not start, or it stopped: the reason takes the screen, frames or not. */
    void showFailure(String line, String detail) {
        status = line;
        statusDetail = detail;
        failed = true;  // the layer stays the guest's: failed hides it in draw and placeLayer
        draw();
    }

    /** A reconnect keeps the current frame baseline unless a failure was covering the panel. */
    void clearFailure(boolean reset) {
        if (!reset && !failed) return;
        layerFramesAtBoot = DisplayLink.frames();
        requestedHz = 0;  // the last boot's rate goes with it: the new guest reports its own
        failed = false;
        status = "";
        statusDetail = "";
        draw();
    }

    void setLink(PanelLink link) {
        if (vision != null && this.link != link) {
            cancelVisionInput();
            dismissVisionHint();
        }
        if (this.link != link) panelKnown = false;  // until the new link reports power
        if (this.link != link && remote != null) tvPhysicalKeys.clear();
        if (mac && this.link != link) cancelContacts(SystemClock.uptimeMillis() * 1000000L);
        int q;
        synchronized (lock) {
            this.link = link;
            q = quarterTurns;
        }
        if (link != null) link.setDisplayQuarterTurns(q);
        onConnection(link, 0);
    }

    /**
     * Whether SpringBoard has been shown the panel's orientation since its Home Screen came up.
     * It starts upright; any other orientation takes the re-send after the Home Screen
     * appears (orientationResync), which a lock must not come before. Any thread.
     */
    boolean orientationSettled() {
        synchronized (lock) { return quarterTurns == 0 || (orientationSynced && !orientationResyncPosted); }
    }

    /** Told (on the main thread) each time the panel has re-sent its orientation to SpringBoard. */
    void onOrientationResynced(Runnable r) {
        onOrientationResynced = r;
    }

    private void fireTvHold() {
        tvHoldStage = TvRemote.HOLD_NONE;
        if (remote == null || !showsIos()) return;
        flushTvTapRelease();
        int stage = remote.onHoldTimeout(SystemClock.uptimeMillis() * 1_000_000L,
                this::sendTvTouch, this::tvKey);
        if (stage == TvRemote.HOLD_ARM_HOME) {
            performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
            syncTvHold();
        } else if (stage != TvRemote.HOLD_NONE) {
            performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
        }
    }

    private void flushTvTapRelease() {
        removeCallbacks(tvTapRelease);
        int key = tvPendingReleaseKey;
        if (key == 0) return;
        tvPendingReleaseKey = 0;
        tvKey(key, false);
    }

    private void syncTvHold() {
        int next = remote != null && showsIos() ? remote.holdStage() : TvRemote.HOLD_NONE;
        if (next == tvHoldStage) return;
        removeCallbacks(tvHold);
        tvHoldStage = next;
        if (next != TvRemote.HOLD_NONE) postDelayed(tvHold, remote.holdDelayMs());
    }

    private void cancelTvRemote(boolean notifyGuest) {
        if (remote == null) return;
        tvZoom.reset();
        removeCallbacks(tvHold);
        tvHoldStage = TvRemote.HOLD_NONE;
        long now = SystemClock.uptimeMillis() * 1_000_000L;
        if (notifyGuest) {
            flushTvTapRelease();
            remote.cancel(now, this::sendTvTouch, this::tvKey);
            tvPhysicalKeys.releaseAll(this::tvKey);
        } else {
            removeCallbacks(tvTapRelease);
            tvPendingReleaseKey = 0;
            remote.cancel(now, null, null);
            tvPhysicalKeys.clear();
        }
    }

    boolean tvPhysicalKey(android.view.KeyEvent e) {
        return remote != null && tvPhysicalKeys.onKey(
                e.getDeviceId(), e.getKeyCode(), e.getAction(), e.getRepeatCount(),
                showsIos(), this::tvKey);
    }

    void tvInputDeviceRemoved(int deviceId) {
        if (remote != null) tvPhysicalKeys.releaseDevice(deviceId, this::tvKey);
    }

    void tvInputFocus(boolean focused) {
        if (remote != null && !focused) tvPhysicalKeys.releaseAll(this::tvKey);
    }

    void tvKey(int key, boolean down) {
        PanelLink target = link;
        if (target == null || remote == null) return;
        if (down) flushTvTapRelease();
        target.hidKey(key >>> 16, key & 0xffff, down);
    }

    void tvPress(int key) {
        PanelLink target = link;
        if (target == null || remote == null) return;
        flushTvTapRelease();
        target.hidKey(key >>> 16, key & 0xffff, true);
        tvPendingReleaseKey = key;
        postDelayed(tvTapRelease, TvRemote.TAP_PRESS_MS);
    }

    /**
     * Shows SpringBoard the panel's orientation again (any thread): the resync after the Home
     * Screen appeared went while an orientation lock held it (OrientationLockSync).
     */
    void resyncOrientation() {
        post(() -> {
            PanelLink target;
            synchronized (lock) { target = link; }
            if (target != null) target.resyncOrientation();
        });
    }

    /** Recomputes orientation from Android's Display and syncs layer transform + guest HID orientation. */
    void syncRotation() {
        if (watch || mac) return;
        int w, h;
        synchronized (lock) {
            w = externalHolder != null && externalWidth > 0 ? externalWidth : getWidth();
            h = externalHolder != null && externalHeight > 0 ? externalHeight : getHeight();
        }
        if (w <= 0 || h <= 0) return;
        layoutScreen(w, h);
        draw();
    }

    /** The window may have moved display, or come to fill it, or stopped. */
    void windowModeChanged() {
        if (refreshDesktop()) {
            cancelTouches();
            syncRotation();  // upright there, the display's way elsewhere
        }
    }

    /**
     * In a desktop window (DesktopWindow.onDesktop), where iOS is upright; elsewhere the
     * display's rotation holds. Kept, as working it out reads the configuration.
     */
    private boolean desktop;

    /** Works out desktop again: whether it changed. */
    private boolean refreshDesktop() {
        Context c = getContext();
        boolean now = c instanceof android.app.Activity && DesktopWindow.onDesktop((android.app.Activity) c);
        if (now == desktop) return false;
        desktop = now;
        if (padDesktop()) {
            // An iPad's desktop window has no zoom of its own (no button, two fingers are
            // iPadOS's): the window is sized instead. A view magnified before comes back whole.
            zooming = false;
            synchronized (lock) {
                zoom = 1f;
                zoomX = zoomY = 0.5f;
            }
            draw();
        }
        refreshControls();
        return true;
    }

    // Large displays can ignore the activity orientation request. Keep frames, touch
    // coordinates and sensor reports in the same orientation even in a wide window.
    void setPortraitLocked(boolean locked) {
        if (portraitLocked == locked) return;
        cancelTouches();
        portraitLocked = locked;
        syncRotation();
    }

    private int displayQuarterTurns(int width, int height) {
        int q = 0;
        if (!watch && !mac && !homeView && vision == null && remote == null && !portraitLocked) {
            Display d = getDisplay();
            // A desktop window (DesktopWindow.onDesktop: Samsung DeX, or Android's desktop on a
            // monitor) never turns with the display: its window is shaped to the device, which
            // is held upright, not as a phone turned on its side because the monitor is wide.
            if (desktop && width > 0 && height > 0) return 0;
            int rot = d != null ? d.getRotation() : Surface.ROTATION_0;
            q = rot & 3;
            boolean naturalLandscape = false;
            if (d != null) {
                Display.Mode mode = d.getMode();
                if (mode != null && mode.getPhysicalWidth() > 0 && mode.getPhysicalHeight() > 0) {
                    naturalLandscape = mode.getPhysicalWidth() > mode.getPhysicalHeight();
                } else if (width > 0 && height > 0) {
                    naturalLandscape = (q == Surface.ROTATION_0 || q == Surface.ROTATION_180)
                            ? (width > height)
                            : (height > width);
                }
            }
            if (naturalLandscape) q = (q + 1) & 3;
        }
        return q;
    }

    // ---- drawing ----

    @Override
    protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
        super.onLayout(changed, left, top, right, bottom);
        // Display callbacks can precede traversal. A posted retry may still see the old
        // bounds, and a locked or split-screen window need never match display parity.
        if (changed && !watch && !mac) syncRotation();
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(right - left, bottom - top);
    }

    @Override
    public android.view.WindowInsets onApplyWindowInsets(android.view.WindowInsets insets) {
        android.view.WindowInsets out = super.onApplyWindowInsets(insets);
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(getWidth(), getHeight());
        return out;
    }

    void refreshGestureExclusion() {
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(getWidth(), getHeight(), true);
    }

    void onDensityChanged() {
        if (zoomButton != null) {
            float d = getResources().getDisplayMetrics().density;
            int size = Math.round(ZOOM_BUTTON_DP * d);
            int margin = Math.round(ZOOM_BUTTON_MARGIN_DP * d);
            android.view.ViewGroup.LayoutParams raw = zoomButton.getLayoutParams();
            if (raw instanceof FrameLayout.LayoutParams) {
                FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) raw;
                lp.width = size;
                lp.height = size;
                lp.leftMargin = margin;
                lp.bottomMargin = margin;
                zoomButton.setLayoutParams(lp);
            }
            zoomButton.invalidate();
        }
        synchronized (lock) {
            trackpadDrawn = false;
        }
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(getWidth(), getHeight());
        draw();
    }

    /**
     * An iPad's desktop window, whose zoom is the window's size (HomeView's, whose zoom frames
     * its picture, keeps it).
     */
    private boolean padDesktop() {
        return desktop && zoomButton != null && !homeView;
    }

    private void updateControls() {
        if (zoomButton != null) {
            int visibility = !failed && showsIos() && !padDesktop() ? VISIBLE : INVISIBLE;
            if (zoomButton.getVisibility() != visibility) {
                zoomButton.setVisibility(visibility);
                // The SurfaceView left a hole across the whole window at startup.
                // Include the newly visible control without waiting for a rotation.
                if (getParent() != null) getParent().requestTransparentRegion(this);
            }
        }
        if (Build.VERSION.SDK_INT >= 29) updateGestureExclusion(getWidth(), getHeight());
    }

    /** Both the zoom button and the gesture exclusion area follow panel visibility on the main thread. */
    private void refreshControls() {
        if (zoomButton == null && Build.VERSION.SDK_INT < 29) return;
        if (Looper.myLooper() == Looper.getMainLooper()) {
            updateControls();
        } else if (controlsRefreshQueued.compareAndSet(false, true)) {
            post(controlsRefresh);
        }
    }

    /**
     * Excludes 200 dp (Android's per-edge cap) along the left edge — and along the right edge
     * where the user turned right-edge-to-Home off — from Android system Back gestures while iOS is
     * showing, and clears exclusions while iOS is unavailable so Android Back still exits the task
     * during boot, sleep, or disconnect. Width scales up to Android's active system-gesture inset
     * so high Back-sensitivity settings stay covered, and the strip sits in the lower-middle thumb
     * zone where horizontal swipes naturally land.
     */
    @android.annotation.TargetApi(29)
    private void updateGestureExclusion(int width, int height) {
        updateGestureExclusion(width, height, false);
    }

    @android.annotation.TargetApi(29)
    @SuppressWarnings("deprecation")
    private void updateGestureExclusion(int width, int height, boolean force) {
        if (!showsIos()) {
            if (exclusionActive || exclusionWidth != 0) {
                exclusionActive = false;
                exclusionWidth = exclusionHeight = 0;
                exclusionLeftW = exclusionRightW = 0;
                setSystemGestureExclusionRects(Collections.emptyList());
            }
            return;
        }
        if (width <= 0 || height <= 0) return;
        float density = getResources().getDisplayMetrics().density;
        int sysLeft = 0, sysRight = 0;
        android.view.WindowInsets wi = getRootWindowInsets();
        if (wi != null) {
            android.graphics.Insets sg = Build.VERSION.SDK_INT >= 30
                    ? wi.getInsetsIgnoringVisibility(android.view.WindowInsets.Type.systemGestures())
                    : wi.getSystemGestureInsets();
            sysLeft = sg.left;
            sysRight = sg.right;
        }
        int minW = (int) Math.ceil(GESTURE_EXCLUSION_WIDTH_DP * density);
        int leftW = Math.min(width / 2, Math.max(minW, sysLeft));
        int rightW = Math.min(width / 2, Math.max(minW, sysRight));
        int exclH = Math.min(height, (int) (GESTURE_EXCLUSION_HEIGHT_DP * density));
        if (leftW <= 0 || exclH <= 0) return;
        boolean excludeRight = MainActivity.rightEdgeForwardsToIos(getContext());
        if (!force && exclusionActive && width == exclusionWidth && height == exclusionHeight
                && leftW == exclusionLeftW && rightW == exclusionRightW
                && excludeRight == exclusionRightEdge && density == exclusionDensity) return;
        exclusionActive = true;
        exclusionWidth = width;
        exclusionHeight = height;
        exclusionLeftW = leftW;
        exclusionRightW = rightW;
        exclusionRightEdge = excludeRight;
        exclusionDensity = density;
        int exclTop = Math.max(0, Math.min(height - exclH, Math.round(height * 0.55f - exclH / 2f)));
        java.util.ArrayList<Rect> rects = new java.util.ArrayList<>(excludeRight ? 2 : 1);
        rects.add(new Rect(0, exclTop, leftW, exclTop + exclH));
        if (excludeRight && rightW > 0) rects.add(new Rect(width - rightW, exclTop, width, exclTop + exclH));
        setSystemGestureExclusionRects(rects);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        boolean hasExternal;
        synchronized (lock) {
            surfaceReady = true;
            surfaceCleared = false;
            trackpadDrawn = false;
            downSince = SystemClock.uptimeMillis();  // nobody saw how long it has been down
            hasExternal = externalHolder != null;
        }
        if (!hasExternal) {
            DisplayLink.surface(this, holder.getSurface());
            color.setGpuBaked(DisplayLink.bakedColor(this));
            color.target(this);
            syncCursorLayer();
            placeLayer();
            applyRateNow();
        }
        draw();
        keepMoving();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (vision != null && (width != surfaceWidth || height != surfaceHeight)) cancelVisionInput();
        boolean hasExternal;
        synchronized (lock) {
            hasExternal = externalHolder != null;
            surfaceCleared = false;
            surfaceWidth = width;
            surfaceHeight = height;
            settleFrames = hasExternal ? 0 : SETTLE_FRAMES;
            settleRetried = false;
            if (hasExternal) trackpadDrawn = false;
        }
        if (!hasExternal) {
            if (!watch && !mac && getWidth() > 0 && getHeight() > 0) layoutScreen(getWidth(), getHeight());
            else layoutScreen(width, height);
        }
        draw();
        removeCallbacks(settle);
        if (!hasExternal) postOnAnimation(settle);
    }

    /**
     * Draws a resized surface again on the frames after the resize. The canvas reports the new size
     * at once, but the buffer it is posted in can still have the previous one, and so can that of a
     * second canvas in the same frame. Where the GPU's layer lies on the surface's window (before
     * Android 14) it takes that buffer's scale and crop, and with no CPU frames nothing else would
     * replace a stale one.
     */
    private void settleSurface() {
        boolean more;
        synchronized (lock) {
            if (!surfaceReady || settleFrames == 0) return;
            more = --settleFrames > 0;
        }
        draw();
        // An idle GPU panel has no more canvas draws coming. If the last lock
        // or post failed, or the canvas still had the old size, give the new
        // surface one more frame. Never spin on an unavailable surface.
        if (!more) {
            synchronized (lock) {
                if (!settleRetried && surfaceReady && externalHolder == null && !watch && !mac
                        && !surfaceCleared && frame == null && !failed && splashStart == 0) {
                    settleRetried = true;
                    settleFrames = 1;
                    more = true;
                }
            }
        }
        if (more) postOnAnimation(settle);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        endFling();
        if (ticking) {
            ticking = false;
            Choreographer.getInstance().removeFrameCallback(tick);
        }
        boolean hasExternal;
        synchronized (drawLock) {
            synchronized (lock) {
                surfaceReady = false;
                surfaceWidth = surfaceHeight = 0;
                settleFrames = 0;
                surfaceCleared = false;
                trackpadDrawn = false;
                hasExternal = externalHolder != null;
            }
            if (!hasExternal) {
                color.target(null);
                DisplayLink.surface(this, null);
            }
        }
    }

    /**
     * Routes rendering to an external display's SurfaceView, or back to the phone view when
     * null. The GPU layer is parented to the view that draws, so it follows onto that display.
     */
    void setExternalSurface(SurfaceView view, int width, int height) {
        SurfaceHolder holder = view != null ? view.getHolder() : null;
        SurfaceView activeView;
        android.view.Surface activeSurface;
        int layoutW, layoutH;
        boolean targetChanged, routingChanged;
        synchronized (drawLock) {
            synchronized (lock) {
                if (holder == externalHolder && width == externalWidth && height == externalHeight) return;
                targetChanged = holder != externalHolder;
                routingChanged = (holder != null) != (externalHolder != null);
                externalHolder = holder;
                externalWidth = width;
                externalHeight = height;
                surfaceCleared = false;
                if (routingChanged && remote != null) {  // the remote magnifies only this screen's picture
                    zoom = 1f;
                    zoomX = zoomY = 0.5f;
                }
                if (holder != null) {
                    trackpadDrawn = false;
                    activeView = view;
                    activeSurface = holder.getSurface();
                    layoutW = width > 0 ? width : getWidth();
                    layoutH = height > 0 ? height : getHeight();
                } else {
                    activeView = this;
                    activeSurface = surfaceReady ? getHolder().getSurface() : null;
                    layoutW = getWidth();
                    layoutH = getHeight();
                }
            }
            if (routingChanged) {
                cancelTouches();
                zooming = false;
                tvZoom.reset();
                touchMode = currentTouchMode();
            }
            if (targetChanged) {
                DisplayLink.surface(this, activeView, activeSurface);
                color.setGpuBaked(activeSurface != null ? DisplayLink.bakedColor(this) : null);
                color.target(activeSurface != null ? activeView : null);
                if (activeSurface != null) syncCursorLayer();
            }
        }
        if (layoutW > 0 && layoutH > 0) layoutScreen(layoutW, layoutH);
        placeLayer();
        if (targetChanged) applyRateNow();
        draw();
        keepMoving();
    }

    private void refreshPixelPerfect(SharedPreferences prefs) {
        boolean enabled = prefs.getBoolean(PhoneDisplay.PIXEL_PERFECT, false);
        if (enabled == pixelPerfect) return;
        cancelTouches();
        pixelPerfect = enabled;
        syncRotation();
    }

    void setAboveNavigationBar(boolean above) {
        if (aboveNavigationBar == above) return;
        aboveNavigationBar = above;
        if (getWidth() > 0 && getHeight() > 0) layoutScreen(getWidth(), getHeight());
    }

    /** The panel's rectangle, centered in the view. */
    private void layoutScreen(int width, int height) {
        int q = displayQuarterTurns(width, height);
        float aspect = defaultAspect;
        int panelWidth = 0, panelHeight = 0;
        long hostSize = 0;  // the host's, where the layout is made for it
        synchronized (lock) {
            if (frame != null) {
                aspect = (float) frame.getWidth() / frame.getHeight();
                panelWidth = frame.getWidth();
                panelHeight = frame.getHeight();
            }
        }
        if (panelWidth == 0 && !watch) {
            // Hardware rendering: the pictures go to the layer, not through the link's frames, so
            // the shape is the one the host's pictures carry, which is the guest's panel. Without
            // it the panel keeps the shape Device gives: the iPhone's, however the guest draws.
            // A watch keeps Device's: the GPU's host draws the iPhone's panel there too, and the
            // case around the panel is sized from the watch's own (WatchCase).
            hostSize = DisplayLink.frameSize();
            int w = (int) (hostSize >>> 32), h = (int) hostSize;
            if (w > 0 && h > 0) {
                aspect = (float) w / h;
                panelWidth = w;
                panelHeight = h;
            } else {
                hostSize = 0;
            }
        }
        boolean rotated = (q & 1) != 0;
        int frameWidth = rotated ? panelHeight : panelWidth;
        int frameHeight = rotated ? panelWidth : panelHeight;
        float displayAspect = rotated && aspect > 0f ? 1f / aspect : aspect;
        float w = Math.min(width, height * displayAspect), h;
        if (watch) {
            w *= getContext() instanceof WatchActivity && ((WatchActivity) getContext()).isInPictureInPictureMode()
                    ? 0.76f : WATCH_FILL;
            if (panelWidth == 0) panelWidth = Device.WATCH.panelWidth;
            // Whole pixels where there is room for two or more of them; a small window takes what fits.
            if (w >= 2 * panelWidth) w = (float) Math.floor(w / panelWidth) * panelWidth;
        }
        h = w / displayAspect;
        boolean nativeSize = pixelPerfect && frameWidth > 0 && frameHeight > 0
                && frameWidth <= width && frameHeight <= height;
        if (nativeSize) {
            w = frameWidth;
            h = frameHeight;
        } else if (!watch && !mac && vision == null && zoomButton == null
                && (Math.abs(width / displayAspect - height) <= width / 320f
                    || (aboveNavigationBar && PhoneDisplay.navigationSeam(width, height, w)))) {
            // A guest height rounded to an even point can leave a hairline at either edge.
            w = width;
            h = height;
        }
        laidOutSize = hostSize;  // 0 where the rectangle is not made for the host's pictures
        float left = (width - w) / 2, top = (height - h) / 2;
        int l, t, r, b;
        PanelLink target;
        synchronized (lock) {
            if (visionReading) zoom = width < height ? 2f : 1.5f;
            if (zoom > 1f) {
                // Larger, about the point the fingers left in the middle; never further than
                // its own edge, so no side of the view is empty that the panel could fill.
                w *= zoom;
                h *= zoom;
                left = w <= width ? (width - w) / 2 : Math.max(width - w, Math.min(0, width / 2f - zoomX * w));
                top = h <= height ? (height - h) / 2 : Math.max(height - h, Math.min(0, height / 2f - zoomY * h));
                zoomX = (width / 2f - left) / w;
                zoomY = (height / 2f - top) / h;
            }
            l = Math.round(left);
            t = Math.round(top);
            r = Math.round(left + w);
            b = Math.round(top + h);
            if (w <= width) {
                l = Math.max(0, l);
                r = Math.min(width, r);
            }
            if (h <= height) {
                t = Math.max(0, t);
                b = Math.min(height, b);
            }
            // Readers must see the transform and its fitted rectangle together.
            quarterTurns = q;
            target = link;
            screen.set(l, t, r, b);
            layoutWidth = width;
            layoutHeight = height;
            nativeSizeLayout = nativeSize;
            outline.rewind();
            if (watch) outline.addRoundRect(screen, (r - l) * WATCH_CORNER, (r - l) * WATCH_CORNER, android.graphics.Path.Direction.CW);
        }
        if (target != null) target.setDisplayQuarterTurns(q);
        pixelScale = panelWidth > 0 ? (r - l) / (float) panelWidth : 0;
        placeLayer();
        Runnable told = onLayout;
        if (told != null) post(told);
    }

    /**
     * How the panel is seen (null: from the front), as WatchCase sees its case; `away` where
     * the watch has its back to the eye (or its edge): nothing of the panel shows then, and
     * no touch reaches it.
     */
    void pose(android.graphics.Matrix m, boolean away) {
        if (!hasPoseSource) hasPoseSource = true;
        boolean hidden;
        synchronized (lock) {
            boolean was = this.away;
            posed = m != null && m.invert(poseBack);
            if (posed) pose.set(m);
            this.away = away || (m != null && !posed);
            hidden = this.away && !was;
        }
        if (hidden) cancelTouches();  // no later event of theirs reaches iOS: they end here
        draw();
    }

    /**
     * Whether the panel can be seen from an angle: what the link brings is drawn here and can;
     * the GPU's layer is the system's, which lays it flat. A layer that starts to show after
     * the watch was turned lies flat at once all the same: draw and onTouchEvent ask this for
     * themselves, and WatchCase, which looks again while it is turned, straightens its case.
     */
    boolean canPose() {
        return DisplayLink.frames() == layerFramesAtBoot;
    }

    private MacTouchMode currentTouchMode() {
        if (!mac) return MacTouchMode.TOUCHSCREEN;
        return externalHolder != null ? MacTouchMode.TRACKPAD : MacTouchMode.get(macTouchPrefs);
    }

    private void refreshMacTouchMode() {
        MacTouchMode mode = currentTouchMode();
        if (mode == touchMode) return;
        cancelContacts(SystemClock.uptimeMillis() * 1000000L);
        touchMode = mode;
    }

    /** Cancel contacts in the mode in which they began. Leave an independent mouse drag alone. */
    private void cancelContacts(long now) {
        cancelContacts(now, false);
    }

    private void cancelContacts(long now, boolean flushEndingBack) {
        if (vision != null) cancelVisionInput();
        endFling();
        if (menuBar != null) menuBar.cancel();
        if (touchMouse != null) touchMouse.cancel(now);
        if (link == null) {
            slots.reset();
            rim.reset();
            externalTouch.reset();
            return;
        }
        slots.cancelAll(now, flushEndingBack);
        externalTouch.cancelAll(now, externalTouchSink);
        if (stylusPointerId >= 0) {
            link.stylus(now, PanelLink.STYLUS_CANCEL, 0, stylusX, stylusY, 0f, 0f, 0f);
            stylusPointerId = -1;
        }
        if (waking) {
            waking = false;
            refreshControls();
            if (wakingPressed) link.key(PanelLink.USAGE_POWER, false);
            wakingPressed = false;
        }
    }

    void cancelTouches() {
        cancelTouches(false);
    }

    /** Ends direct contacts from an external touchscreen without touching the phone trackpad. */
    void cancelExternalTouches() {
        if (externalTouch.isEmpty()) return;
        externalTouch.cancelAll(SystemClock.uptimeMillis() * 1000000L, externalTouchSink);
    }

    private void cancelTouches(boolean forZoom) {
        long now = SystemClock.uptimeMillis() * 1000000L;
        if (remote != null) {
            if (forZoom) remote.cancelTouch(now, this::sendTvTouch);
            else cancelTvRemote(true);
        }
        cancelContacts(now);
        if (link == null) return;
        mouseHasLast = false;
        mouseSplashPress = false;
        if (pen.reset() | mouseButtons != 0) {  // a pen's right click lets go too
            mouseButtons = 0;
            link.pointer(now, 0, 0, 0f, 0f);
        }
    }

    static final class PerformanceSnapshot {
        final long linkFrames;
        final boolean connected, panelOn;
        final int requestedHz;

        private PerformanceSnapshot(long linkFrames, boolean connected, boolean panelOn, int requestedHz) {
            this.linkFrames = linkFrames;
            this.connected = connected;
            this.panelOn = panelOn;
            this.requestedHz = requestedHz;
        }
    }

    PerformanceSnapshot performanceSnapshot() {
        synchronized (lock) {
            return new PerformanceSnapshot(linkFrames, connected, panelOn, requestedHz);
        }
    }

    /** The panel's rectangle in this view, and how many of this screen's pixels one of its own is. */
    void screen(RectF out) {
        synchronized (lock) { out.set(screen); }
    }

    float pixelScale() {
        return pixelScale;
    }

    /** Told (on the main thread) when the panel's rectangle changes. */
    void onLayout(Runnable r) {
        onLayout = r;
    }

    // Main thread: the Lock Screen setting's wanted state, and whether the panel's
    // power state has been reported at all (a recreated panel's initial lit is a
    // guess, not knowledge, and pressing on it could wake a locked guest).
    private final LockScreen.LockGate lockGate = new LockScreen.LockGate();
    private boolean panelKnown;
    private final Handler sideButtonHandler = new Handler(Looper.getMainLooper());

    /**
     * The user is leaving: iOS should lock, where Settings asks for its Lock Screen.
     * The press happens now if the panel is known lit, or when its state lands if it
     * is not known yet; a dark panel is never pressed, since the button toggles and
     * pressing it would wake iOS behind the user's back. Main thread.
     */
    void lockGuest() {
        wantGuestLocked(true);
    }

    /**
     * The user is back: iOS should wake to its Lock Screen, where Settings asks for
     * it. As lockGuest, in the other direction. Main thread.
     */
    void wakeGuest() {
        wantGuestLocked(false);
    }

    /** A lock/wake want is still settling; its link must stay up to hear the report. */
    boolean guestLockPending() {
        return lockGate.pending();
    }

    /** The Lock Screen setting went off: no wanted state, no press on the next report. */
    void cancelGuestLock() {
        lockGate.cancel();
    }

    private void wantGuestLocked(boolean locking) {
        long now = SystemClock.uptimeMillis();
        boolean known, on;
        synchronized (lock) {
            if (watch || mac || zoomButton != null || failed || externalHolder != null) {
                lockGate.cancel();  // a failed guest is not pressed
                return;
            }
            // A guest still reconnecting (or under the boot splash, which a slow
            // reattachment to a running guest also shows) is not a reason to drop the
            // want: record it against an unknown panel and let the first power report
            // or the splash ending decide, or a quick return finds iOS still locked
            // behind a dark panel. But a guest already confirmed running (ready)
            // under the splash has a known power state: leaving again before the
            // splash fades must press from it, since no further report may come and
            // the destroyed surface cannot finish the splash to reconcile later. A
            // disconnected panel's retained state does not count: its press would be
            // dropped silently, so the want stays pending for the reconnect report.
            known = panelKnown && link != null
                    && (splashStart == 0 ? up(now) : connected && ready);
            on = panelOn;
        }
        if (lockGate.want(locking, known, on, now)) pressSideButton();
    }

    /** A panel power report landed: press if the guest is on the wrong side. Main thread. */
    private void reconcileGuestLock() {
        reconcileGuestLock(true);
    }

    /**
     * As reconcileGuestLock; freshReport is false for the press retry timer, whose
     * look at the last report must not settle a want a still-landing press the other
     * way is about to undo. Under the boot splash the want is kept, not cancelled --
     * a slow reattachment to a running, dark guest shows the splash too, and its
     * wake must survive it -- except that a dark report with a wake wanted presses
     * at once: that guest is running and locked, not booting. Main thread.
     */
    private void reconcileGuestLock(boolean freshReport) {
        synchronized (lock) {
            if (failed || externalHolder != null) {
                lockGate.cancel();
                return;
            }
            // A fresh report from a running guest decides even under the splash, in
            // either direction: dark with a wake wanted, or lit (Home Screen up, so
            // not a fresh boot) with a lock wanted after leaving again mid-splash.
            // The surface may be destroyed before the splash can fade, so waiting
            // for it would strand the want.
            boolean runningReport = freshReport && panelKnown
                    && (ready || (!panelOn && lockGate.wantsAwake()));
            if (splashStart != 0 && !runningReport)
                return;  // kept: the splash ending reconciles again
        }
        if (lockGate.reconcile(panelKnown, panelOn, SystemClock.uptimeMillis(), freshReport))
            pressSideButton();
    }

    private void pressSideButton() {
        PanelLink l;
        synchronized (lock) {
            l = link;
        }
        if (l == null) return;
        l.key(PanelLink.USAGE_POWER, true);
        // Released on the main looper, not the view: a view detached inside the press
        // (task swiped away) must not leave the guest holding its side button.
        sideButtonHandler.postDelayed(() -> l.key(PanelLink.USAGE_POWER, false),
                LockScreen.SIDE_BUTTON_MS);
        // A press iOS did not take brings no power report to reconcile on; look again
        // once it should have landed. A confirmed press has cleared the want by then.
        sideButtonHandler.postDelayed(() -> reconcileGuestLock(false),
                LockScreen.SIDE_BUTTON_RETRY_MS + 100);
    }

    /** Where the GPU's own pictures go, when the host sends those (DisplayLink), and how much they show. */
    private void placeLayer() {
        int l, t, w, h, q;
        float alpha;
        synchronized (lock) {
            // SurfaceView stretches its surface to the view. Across rotation they
            // can have opposite aspect ratios. Keep screen in view pixels for
            // touches and zoom, and map both edges into the layer's parent.
            float sx = 1, sy = 1;
            if (!watch && !mac && externalHolder == null) {
                sx = PhoneDisplay.surfaceScale(layoutWidth, surfaceWidth);
                sy = PhoneDisplay.surfaceScale(layoutHeight, surfaceHeight);
            }
            l = Math.round(screen.left * sx);
            t = Math.round(screen.top * sy);
            w = Math.round(screen.right * sx) - l;
            h = Math.round(screen.bottom * sy) - t;
            q = quarterTurns;
            alpha = shown(SystemClock.uptimeMillis());
        }
        // A failure keeps the layer hidden here too: a relayout or a power update must not
        // bring it back over the reason.
        DisplayLink.alpha(this, failed ? 0 : alpha);
        DisplayLink.panel(this, l, t, w, h, q, panelOn);
    }

    private void draw() {
        synchronized (drawLock) {  // the link's thread, the main one and a boot's all draw
            float alpha;
            boolean byFrame;
            boolean triggerOrientationResync = false;
            SurfaceHolder target;
            boolean showTrackpad;
            boolean layerOnScreen = DisplayLink.onScreen(this);
            synchronized (lock) {
                target = externalHolder != null ? externalHolder : (surfaceReady ? getHolder() : null);
                if (target == null) return;
                if (layerOnScreen) frame = null;
                showTrackpad = externalHolder != null && surfaceReady;
                byFrame = frame == null;  // the link's pictures, not the GPU's, are the panel here
            }
            // The link's frames give the shape once they come; under hardware rendering none do,
            // so the shape is the size its pictures carry, and a size that is not the one the
            // rectangle was made for makes it again (the first picture comes after the surface's
            // first layout; the app coming back to the front makes one too).
            if (byFrame) layoutByFrameSize();
            boolean needCanvas;
            long now;
            float shown;
            synchronized (lock) {
                target = externalHolder != null ? externalHolder : (surfaceReady ? getHolder() : null);
                if (target == null) return;
                showTrackpad = externalHolder != null && surfaceReady && !trackpadDrawn;
                now = SystemClock.uptimeMillis();
                shown = iosShown(now);
                boolean empty = !failed && frame == null && splashStart == 0;
                needCanvas = !empty || !surfaceCleared;
                alpha = shown(now);
                if (!failed && alpha > 0f && !orientationSynced) {
                    orientationSynced = true;
                    orientationResyncPosted = true;
                orientationResyncGen++;
                    if (stats != null) orientationSyncedBoot = stats;
                    triggerOrientationResync = true;
                }
            }
            if (needCanvas) {
                Canvas c = null;
                try {
                    c = target.lockHardwareCanvas();
                } catch (IllegalStateException | IllegalArgumentException ignored) {
                    // Surface torn down concurrently.
                }
                if (c != null) {
                    boolean cleared = false;
                    try {
                        synchronized (lock) {
                            c.drawColor(Color.BLACK);
                            c.save();
                            if (!watch && !mac && (layoutWidth != c.getWidth() || layoutHeight != c.getHeight()))
                                c.scale(PhoneDisplay.surfaceScale(layoutWidth, c.getWidth()),
                                        PhoneDisplay.surfaceScale(layoutHeight, c.getHeight()));
                            boolean turned = canPose();  // under the GPU's layer the panel lies flat
                            if (posed && turned) c.concat(pose);
                            if (away && turned) c.clipRect(0, 0, 0, 0);
                            else if (watch) c.clipPath(outline); else c.clipRect(screen);
                            if (failed) {
                                // iOS is gone: the reason is the screen, whatever the link still sends
                                // from a panel that answers but goes nowhere.
                                drawFailure(c);
                            } else {
                                // The frames the link brings are under the animation, which fades off them;
                                // the GPU's layer is over it and fades in instead (placeLayer), the animation
                                // whole under it.
                                if (frame != null && panelOn && shown > 0) {
                                    if (quarterTurns == 0) {
                                        c.drawBitmap(frame, null, screen, bitmapPaint);
                                    } else {
                                        frameMatrix.reset();
                                        frameMatrix.postTranslate(-frame.getWidth() / 2f, -frame.getHeight() / 2f);
                                        frameMatrix.postRotate(quarterTurns == 1 ? 270f : (quarterTurns == 2 ? 180f : 90f));
                                        float rw = (quarterTurns & 1) != 0 ? frame.getHeight() : frame.getWidth();
                                        float rh = (quarterTurns & 1) != 0 ? frame.getWidth() : frame.getHeight();
                                        frameMatrix.postScale(screen.width() / rw, screen.height() / rh);
                                        frameMatrix.postTranslate(screen.centerX(), screen.centerY());
                                        c.drawBitmap(frame, frameMatrix, bitmapPaint);
                                    }
                                }
                                if (frame != null && panelOn && shown > 0 && canPose() && cursorVisible && cursorBitmap != null
                                        && cursorPanelW > 0 && cursorPanelH > 0 && cursorW > 0 && cursorH > 0) {
                                    float sx = screen.width() / cursorPanelW;
                                    float sy = screen.height() / cursorPanelH;
                                    RectF dst = new RectF(
                                            screen.left + cursorX * sx,
                                            screen.top + cursorY * sy,
                                            screen.left + (cursorX + cursorW) * sx,
                                            screen.top + (cursorY + cursorH) * sy);
                                    float cursorAlpha = shown;
                                    if (cursorAlpha < 1f) {
                                        Paint cp = new Paint(bitmapPaint);
                                        cp.setAlpha((int) (255 * cursorAlpha));
                                        c.drawBitmap(cursorBitmap, null, dst, cp);
                                    } else {
                                        c.drawBitmap(cursorBitmap, null, dst, bitmapPaint);
                                    }
                                }
                                if (splashStart != 0) drawSplash(c, splashTime(now), frame != null ? 1 - shown : 1);
                            }
                            c.restore();
                            cleared = !failed && frame == null && splashStart == 0;
                        }
                    } finally {
                        int width = c.getWidth(), height = c.getHeight();
                        boolean posted = true;
                        try {
                            target.unlockCanvasAndPost(c);
                        } catch (IllegalStateException | IllegalArgumentException ignored) {
                            posted = false;
                        }
                        synchronized (lock) {
                            boolean sized = watch || mac || externalHolder != null
                                    || (width == surfaceWidth && height == surfaceHeight);
                            surfaceCleared = posted && cleared && sized && settleFrames == 0;
                        }
                    }
                }
            }
            if (triggerOrientationResync) {
                removeCallbacks(orientationResync);
                postDelayed(orientationResync, 300);
            }
            if (showTrackpad && drawTrackpad()) {
                synchronized (lock) { trackpadDrawn = true; }
            }
            // A failure shows nothing of the GPU's own layer, whatever the link says it has
            // ready: the reason is the screen.
            DisplayLink.alpha(this, failed ? 0 : alpha);
            refreshControls();
        }
    }

    private boolean drawTrackpad() {
        SurfaceHolder phone = getHolder();
        Canvas c = null;
        try {
            c = phone.lockHardwareCanvas();
        } catch (IllegalStateException | IllegalArgumentException ignored) {
            return false;
        }
        if (c == null) return false;
        try {
            int w = c.getWidth(), h = c.getHeight();
            float d = getResources().getDisplayMetrics().density;
            c.drawColor(0xFF0A0A0C);
            float pad = 16f * d, radius = 24f * d;
            RectF box = new RectF(pad, pad, Math.max(pad + 1, w - pad), Math.max(pad + 1, h - pad));
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            p.setStyle(Paint.Style.FILL);
            p.setColor(0xFF111115);
            c.drawRoundRect(box, radius, radius, p);
            p.setStyle(Paint.Style.STROKE);
            p.setStrokeWidth(Math.max(1f, d));
            p.setColor(0xFF242429);
            c.drawRoundRect(box, radius, radius, p);

            p.setStyle(Paint.Style.FILL);
            p.setTextAlign(Paint.Align.CENTER);
            p.setColor(0xFFAEAEB2);
            p.setTextSize(16f * d);
            c.drawText(getContext().getString(remote != null ? R.string.tv_remote : R.string.settings_mac_trackpad),
                    w / 2f, h * 0.48f, p);
            p.setColor(0xFF6E6E73);
            p.setTextSize(12f * d);
            c.drawText(getContext().getString(remote != null ? R.string.tv_remote_hint : R.string.settings_mac_trackpad_hint),
                    w / 2f, h * 0.48f + 24f * d, p);
            return true;
        } finally {
            try { phone.unlockCanvasAndPost(c); } catch (IllegalStateException | IllegalArgumentException ignored) { }
        }
    }

    /** The GPU draws above the SurfaceView canvas. Keep the button in the window above both. */
    View withZoomButton() {
        FrameLayout all = new FrameLayout(getContext());
        // The view that got the first finger keeps the whole gesture, even over the button.
        all.setMotionEventSplittingEnabled(false);
        all.addView(this);
        float d = getResources().getDisplayMetrics().density;
        int size = Math.round(ZOOM_BUTTON_DP * d);
        FrameLayout.LayoutParams layout = new FrameLayout.LayoutParams(size, size, Gravity.BOTTOM | Gravity.LEFT);
        layout.leftMargin = layout.bottomMargin = Math.round(ZOOM_BUTTON_MARGIN_DP * d);
        all.addView(zoomButton, layout);
        return all;
    }

    private final class ZoomButton extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);

        ZoomButton(Context context) {
            super(context);
            setVisibility(INVISIBLE);
            setContentDescription(context.getString(zoomAction(true)));
            setOnClickListener(v -> setZoomTakes(!zoomTakes));
        }

        @Override
        protected void drawableStateChanged() {
            super.drawableStateChanged();
            invalidate();
        }

        @Override
        protected void onDraw(Canvas c) {
            float d = getResources().getDisplayMetrics().density;
            float x = getWidth() / 2f, y = getHeight() / 2f, r = Math.min(x, y);
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(isPressed() ? 0xCC3A3A3C : 0xAA1C1C1E);
            c.drawCircle(x, y, r, paint);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(1.8f * d);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setColor(zoomTakes ? 0xFFFFFFFF : 0xFF8E8E93);
            float lens = r * 0.34f, cx = x - r * 0.08f, cy = y - r * 0.08f;
            c.drawCircle(cx, cy, lens, paint);
            float k = 0.7071f;
            c.drawLine(cx + lens * k, cy + lens * k, cx + lens * k + r * 0.3f, cy + lens * k + r * 0.3f, paint);
            c.drawLine(cx - lens * 0.5f, cy, cx + lens * 0.5f, cy, paint);
            if (zoomTakes) c.drawLine(cx, cy - lens * 0.5f, cx, cy + lens * 0.5f, paint);
        }
    }

    private int zoomAction(boolean takes) {
        if (homeView) return takes ? R.string.homeview_zoom_guest : R.string.homeview_zoom_panel;
        return takes ? R.string.pad_zoom_guest : R.string.pad_zoom_panel;
    }

    /** Only the iPad persists the choice. HomeView starts with panel zoom each time. */
    private void setZoomTakes(boolean takes) {
        if (padZoomPrefs != null) padZoomPrefs.edit().putBoolean(PAD_ZOOM, takes).apply();
        // The preference listener applies the change (and keeps a second live view in step);
        // with no prefs it is applied here at once.
        if (padZoomPrefs == null) applyZoomTakes(takes);
    }

    /** Applies the zoom routing on the main thread: the gesture reads zoomTakes there. */
    private void applyZoomTakes(boolean takes) {
        if (zoomTakes == takes) return;
        zoomTakes = takes;
        if (!takes) {  // a gesture the view held ends: the next is the guest's
            zooming = false;
            tvZoom.reset();
        }
        if (zoomButton != null) {
            zoomButton.setContentDescription(getContext().getString(zoomAction(takes)));
            zoomButton.invalidate();
        }
    }

    /**
     * Two fingers that are the view's: the panel grows by how far
     * they part and goes where they go, the point of it that was between them staying between
     * them. True while the gesture is the view's: iOS sees none of it.
     */
    private boolean zoomTouch(MotionEvent e) {
        int action = e.getActionMasked();
        if (!zoomTakes) return false;
        if (remote != null) {
            boolean wasTracking = tvZoom.tracking;
            boolean hasTwo = e.getPointerCount() >= 2;
            float x0 = hasTwo ? e.getX(0) : 0f, y0 = hasTwo ? e.getY(0) : 0f;
            float x1 = hasTwo ? e.getX(1) : 0f, y1 = hasTwo ? e.getY(1) : 0f;
            int state = tvZoom.onTouch(action, e.getPointerCount(), x0, y0, x1, y1,
                    timeOf(e), remote, this::sendTvTouch, this::tvKey);
            if (state == TvRemote.ZoomArbitrator.IGNORED) return false;
            if (state == TvRemote.ZoomArbitrator.PENDING) {
                if (!wasTracking) {
                    cancelTouches(true);
                    zoomSpan = tvZoom.downSpan;
                    synchronized (lock) {
                        zoomFrom = zoom;
                        if (!screen.isEmpty()) {
                            zoomAtX = (tvZoom.downMx - screen.left) / Math.max(1f, screen.width());
                            zoomAtY = (tvZoom.downMy - screen.top) / Math.max(1f, screen.height());
                        }
                    }
                }
                return true;
            }
            if (state == TvRemote.ZoomArbitrator.RESET_SPAN) {
                zoomSpan = 0;
                return true;
            }
            if (action != MotionEvent.ACTION_MOVE || e.getPointerCount() != 2) return true;
            syncTvHold();
        } else {
            if (!zooming) {
                if (action != MotionEvent.ACTION_POINTER_DOWN || e.getPointerCount() < 2) return false;
                cancelTouches(true);  // the first finger's touch was iOS's until now: it ends there
                zooming = true;
                zoomSpan = 0;  // measured at the first move
            }
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                zooming = false;
                return true;
            }
            if (action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_POINTER_DOWN) {
                zoomSpan = 0;  // other fingers: the gesture goes on from where they are
                return true;
            }
            if (action != MotionEvent.ACTION_MOVE || e.getPointerCount() < 2) return true;
        }
        float x0 = e.getX(0), y0 = e.getY(0), x1 = e.getX(1), y1 = e.getY(1);
        float span = (float) Math.hypot(x1 - x0, y1 - y0), mx = (x0 + x1) / 2, my = (y0 + y1) / 2;
        int width = getWidth(), height = getHeight();
        boolean reset = false;
        synchronized (lock) {
            if (zoomSpan <= 0 || screen.isEmpty()) {
                zoomSpan = Math.max(1f, span);
                zoomFrom = zoom;
                zoomAtX = (mx - screen.left) / Math.max(1f, screen.width());
                zoomAtY = (my - screen.top) / Math.max(1f, screen.height());
                return true;
            }
            float to = Math.max(1f, Math.min(ZOOM_MOST, zoomFrom * span / zoomSpan));
            float w = screen.width() / zoom * to, h = screen.height() / zoom * to;
            visionReading = false;
            zoom = to;
            // The point that was between the fingers is between them still: the midpoint's travel pans.
            zoomX = (width / 2f - (mx - zoomAtX * w)) / w;
            zoomY = (height / 2f - (my - zoomAtY * h)) / h;
            // No side of the view goes empty that the panel could fill: the pan is bounded as
            // layoutScreen bounds it, so a fling cannot push the panel's edge past the view's.
            zoomX = w <= width ? 0.5f : Math.max(width / (2f * w), Math.min(1f - width / (2f * w), zoomX));
            zoomY = h <= height ? 0.5f : Math.max(height / (2f * h), Math.min(1f - height / (2f * h), zoomY));
            // Anchor on the view as clamped, so the next move pans from where the panel stands:
            // a drag back from past the edge is not held by the overshoot.
            zoomAtX = (mx - (width / 2f - zoomX * w)) / w;
            zoomAtY = (my - (height / 2f - zoomY * h)) / h;
            if (to <= 1f) {  // back to whole: centre it again so no pan strands it off-screen
                zoomX = zoomY = 0.5f;
                reset = true;
            }
        }
        if (reset) cancelTouches(true);  // a settled view is a fresh surface for the next touch
        layoutScreen(width, height);
        draw();
        return true;
    }

    /**
     * iOS did not start, or it stopped: which, and the log's word on it, where the picture
     * would be. The link can still answer (a panel that never reached SpringBoard): frames do
     * not take this away.
     */
    private void drawFailure(Canvas c) {
        textPaint.setAlpha(230);
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTextSize(screen.width() * 0.045f);
        c.drawText(status, screen.centerX(), screen.centerY() - screen.width() * 0.03f, textPaint);
        textPaint.setTextSize(screen.width() * 0.03f);
        float room = screen.width() * 0.92f;
        String said = statusDetail;  // one read: a boot's word can land meanwhile
        android.text.TextPaint line = new android.text.TextPaint(textPaint);
        line.setTextAlign(Paint.Align.LEFT);
        android.text.StaticLayout detail = android.text.StaticLayout.Builder
                .obtain(said, 0, said.length(), line, (int) room)
                .setAlignment(android.text.Layout.Alignment.ALIGN_CENTER)
                .setMaxLines(3)
                .setEllipsize(android.text.TextUtils.TruncateAt.END)
                .build();
        c.save();
        c.translate(screen.centerX() - room / 2, screen.centerY());
        detail.draw(c);
        c.restore();
    }

    /**
     * Lays the panel out again where the host's pictures are a size the rectangle was not made
     * for. The main thread's: the link calls it through DisplayLink.onFrameSize, and a draw does
     * it too, for a picture that came while the view was drawing.
     */
    void layoutByFrameSize() {
        long size = DisplayLink.frameSize();
        if (size == 0 || size == laidOutSize || watch) return;
        int w, h;
        synchronized (lock) {
            w = externalHolder != null && externalWidth > 0 ? externalWidth : getWidth();
            h = externalHolder != null && externalHeight > 0 ? externalHeight : getHeight();
        }
        if (w <= 0 || h <= 0) return;
        layoutScreen(w, h);
    }

    /** Syncs SurfaceFlinger colour transform with the GPU layer's baked display colour matrix. */
    void syncColorTransform() {
        color.setGpuBaked(DisplayLink.bakedColor(this));
    }

    /** Commits a GPU buffer/visibility transaction atomically with any parent colour transform change. */
    boolean applyWithColor(float[] baked, long nativeCtx) {
        return color.applyGpuBakedAtomic(baked, tx -> DisplayLink.commitNativeTx(nativeCtx, tx));
    }

    /** Clears the CPU fallback bitmap and its staging buffer once the GPU layer has completed on screen. */
    void onLayerShown() {
        syncColorTransform();
        if (!DisplayLink.onScreen(this)) return;
        boolean hadFrame;
        synchronized (lock) {
            ++layerEpoch;
            if (link != null) link.releaseFrameBuffer();
            hadFrame = frame != null;
            frame = null;
        }
        // A resumed visionOS panel may already have finished layout with
        // alpha zero. A same-size first frame won't trigger a new layout,
        // and a completed boot has no splash animation left to redraw it.
        if (hadFrame || vision != null) draw();
        // A Mac's or a TV's first frame says that its system is up (up()), and may come once
        // the animation is still: fade it now, not at readyAtLatest.
        keepMoving();
    }

    /** Keeps the picture moving while an animation tells its story or fades, or may soon start. */
    private void keepMoving() {
        boolean moving;
        synchronized (lock) {
            long now = SystemClock.uptimeMillis();
            boolean up = up(now);
            moving = (surfaceReady || externalHolder != null) && (splashStart == 0 ? !up && !bootShown
                    : splashFade != 0 || up || now - splashStart < (long) (BootAnimation.INTRO * 1000));
        }
        if (moving && !ticking) {
            ticking = true;
            Choreographer.getInstance().postFrameCallback(tick);
        }
    }

    /** How far into its story the animation is at `now`, in seconds: it holds still at the end. Holds lock. */
    private float splashTime(long now) {
        return Math.min(BootAnimation.INTRO, (now - splashStart) / 1000f);
    }

    /**
     * How much of iOS shows at `now`, from 0 (the animation alone) to 1 (iOS alone), and
     * the animation's state moved on to then. Holds lock.
     */
    private float iosShown(long now) {
        if (!up(now)) {
            splashFade = 0;
            if (!bootShown && splashStart == 0 && now - downSince >= SPLASH_AFTER_MS) splashStart = now;
        } else if (splashStart != 0) {
            if (splashFade == 0 && homeShown(now) && now - splashStart >= (long) (BootAnimation.INTRO * 1000))
                splashFade = now;
            if (splashFade != 0 && now - splashFade >= SPLASH_FADE_MS) {
                splashStart = splashFade = 0;
                // A lock/wake want recorded under the splash decides now.
                sideButtonHandler.post(() -> reconcileGuestLock(false));
            }
        }
        if (splashStart == 0 && up(now)) {
            // The panel disappears several seconds before launchd finishes Power Off.
            // Replaying the intro here makes the shutdown look like another boot.
            if (!mac && !watch) bootShown = true;
            if (stats != null) stats.show(); else Kernel.shown();
        }
        return shown(now);
    }

    /** The Apple logo is gone from iOS's screen, the Home Screen there (class comment). Holds lock. */
    private boolean homeShown(long now) {
        if (!ready) return true;  // up without a word (READY_AT_LATEST_MS): no telling
        long frames = DisplayLink.frames() + linkFrames;
        if (frames != framesSeen) {
            framesSeen = frames;
            lastFrameAt = now;
            if (firstFrameAt == 0 && frames != framesAtReady) firstFrameAt = now;
        }
        if (firstFrameAt == 0) return now - readyAt >= NO_FRAMES_MS;
        return now - lastFrameAt >= QUIET_MS || now - firstFrameAt >= MOVING_MS;
    }

    /** Vulkan can present through the layer or copy into the panel bitmap. Holds lock. */
    private boolean visionHasFrame() {
        return DisplayLink.frames() > layerFramesAtBoot || (frame != null && linkFrames > linkBaseline);
    }

    /** iOS is there with its Home Screen (or should be by now). Holds lock. */
    private boolean up(long now) {
        // SurfBoard does not write the iOS HomeScreen marker. A socket or a
        // timeout alone says nothing about whether the compositor presented.
        if (vision != null) return connected && visionSceneStarted && visionHasFrame();
        // None of WindowServer, PineBoard or BreadBoard writes the iOS home-ready marker.
        // A companion can already have a live face when the phone reopens it.
        // Carousel does not publish SpringBoard's home-ready marker either.
        if (mac || remote != null || homeView || WatchActivity.companion) return connected && (DisplayLink.frames() + linkFrames > 0 || now - connectedAt >= readyAtLatest);
        return BootWait.panelReady(connected, ready, bootShown, now - connectedAt, readyAtLatest);
    }

    /** iosShown without moving anything on. Holds lock. */
    private float shown(long now) {
        if (splashStart == 0) return up(now) ? 1 : 0;  // not yet started: black
        return splashFade == 0 ? 0 : Math.min(1, (float) (now - splashFade) / SPLASH_FADE_MS);
    }

    /** The animation `t` seconds in, over the panel; under it, once its story is told, the status. */
    private void drawSplash(Canvas c, float t, float opacity) {
        int saved = opacity < 1 ? c.saveLayerAlpha(screen, (int) (255 * opacity)) : c.save();
        c.drawColor(Color.BLACK);
        float scale = Math.min(screen.width(), screen.height());
        float unit = scale * SPLASH_WIDTH / BootAnimation.WIDTH;
        float cy = screen.centerY() - (BootAnimation.TOP + BootAnimation.BOTTOM) / 2 * unit;
        animation.draw(c, screen.centerX(), cy, unit, t);
        float told = Math.max(0, Math.min(1, (t - BootAnimation.INTRO + 0.6f) / 0.6f));
        if (told > 0) {
            float y = cy + BootAnimation.BOTTOM * unit + scale * 0.14f;
            textPaint.setAlpha((int) (200 * told));
            textPaint.setTextSize(scale * 0.045f);
            c.drawText(status, screen.centerX(), y, textPaint);
            textPaint.setTextSize(scale * 0.03f);
            // The detail is a line of the log: a boot's failure can be longer than the panel is
            // wide, and its start - the process and its signal - is what is looked for. Two
            // lines, the second cut short, rather than one that loses both ends.
            float room = screen.width() * 0.92f;
            String said = statusDetail;  // one read: a boot's word can land meanwhile
            android.text.TextPaint line = new android.text.TextPaint(textPaint);
            line.setTextAlign(Paint.Align.LEFT);
            android.text.StaticLayout detail = android.text.StaticLayout.Builder
                    .obtain(said, 0, said.length(), line, (int) room)
                    .setAlignment(android.text.Layout.Alignment.ALIGN_CENTER)
                    .setMaxLines(2)
                    .setEllipsize(android.text.TextUtils.TruncateAt.END)
                    .build();
            c.save();
            c.translate(screen.centerX() - room / 2, y + scale * 0.07f - line.getTextSize());
            detail.draw(c);
            c.restore();
        }
        c.restoreToCount(saved);
    }

    // ---- the link (its reader thread) ----

    private boolean skipLinkFrame() {
        if (!DisplayLink.onScreen(this)) return false;
        boolean hadFrame;
        synchronized (lock) {
            hadFrame = frame != null;
            frame = null;
            ++linkFrames;
        }
        if (hadFrame) draw();
        return true;
    }

    @Override
    public boolean onFrame(int width, int height, ByteBuffer pixels) {
        if (skipLinkFrame()) return false;
        boolean resized = false;
        // Keep a bitmap immutable until the canvas that references it is posted.
        synchronized (drawLock) {
            if (skipLinkFrame()) return false; // GPU may have taken over while waiting
            Bitmap next;
            int epoch;
            synchronized (lock) {
                next = frame;
                epoch = layerEpoch;
            }
            // drawLock protects the pixels. Touch mapping only needs the published geometry.
            if (next == null || next.getWidth() != width || next.getHeight() != height) {
                next = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
                resized = true;
            }
            next.copyPixelsFromBuffer(pixels);
            synchronized (lock) {
                ++linkFrames;
                if (epoch != layerEpoch) return false; // the GPU took over during the copy
                frame = next;
            }
        }
        if (resized) {
            int lw, lh;
            synchronized (lock) {
                lw = externalHolder != null && externalWidth > 0 ? externalWidth : getWidth();
                lh = externalHolder != null && externalHeight > 0 ? externalHeight : getHeight();
            }
            if (lw > 0 && lh > 0) layoutScreen(lw, lh);
        }
        draw();
        return true;
    }

    private void syncCursorLayer() {
        byte[] rgba;
        int imgW, imgH, x, y, w, h, pw, ph;
        boolean vis;
        synchronized (lock) {
            rgba = cursorRgba;
            imgW = cursorImgW;
            imgH = cursorImgH;
            x = cursorX;
            y = cursorY;
            w = cursorW;
            h = cursorH;
            pw = cursorPanelW;
            ph = cursorPanelH;
            vis = cursorVisible;
        }
        if (rgba != null && imgW > 0 && imgH > 0) {
            DisplayLink.cursorImage(this, imgW, imgH, rgba);
        }
        DisplayLink.cursorPos(this, x, y, w, h, pw, ph, vis);
    }

    @Override
    public void onCursorImage(int width, int height, ByteBuffer pixels) {
        byte[] rgba = java.util.Arrays.copyOf(pixels.array(), width * height * 4);
        boolean cpu;
        synchronized (lock) {
            cursorRgba = rgba;
            cursorImgW = width;
            cursorImgH = height;
            if (cursorBitmap == null || cursorBitmap.getWidth() != width || cursorBitmap.getHeight() != height) {
                cursorBitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            }
            pixels.rewind();
            cursorBitmap.copyPixelsFromBuffer(pixels);
            cpu = frame != null && canPose();
        }
        DisplayLink.cursorImage(this, width, height, rgba);
        if (cpu) draw();
    }

    @Override
    public void onCursorPos(int x, int y, int w, int h, int panelW, int panelH, boolean visible) {
        boolean cpu;
        synchronized (lock) {
            cursorX = x;
            cursorY = y;
            cursorW = w;
            cursorH = h;
            cursorPanelW = panelW;
            cursorPanelH = panelH;
            cursorVisible = visible;
            cpu = frame != null && canPose();
        }
        DisplayLink.cursorPos(this, x, y, w, h, panelW, panelH, visible);
        if (cpu) draw();
    }

    private int guestBrightness = -1;  // main thread
    private BootStats guestBrightnessBoot;  // boot that supplied guestBrightness; main thread

    void applyBrightness(Activity a) {
        WindowBrightness.apply(a, guestBrightness);
    }

    @Override
    public void onBrightness(PanelLink source, int percent) {
        post(() -> {
            BootStats boot;
            synchronized (lock) {
                if (link != source) return;
                boot = stats;
            }
            guestBrightnessBoot = boot;
            guestBrightness = percent;
            if (getContext() instanceof Activity) applyBrightness((Activity) getContext());
        });
    }

    @Override
    public void onPower(PanelLink source, boolean on, int hz) {
        // A stopped reader may finish a packet after the replacement has sent its state.
        synchronized (lock) {
            if (source != link) return;
            panelOn = on;
            // Keep the maximum reported rate until clearFailure resets it.
            if (hz > requestedHz) requestedHz = hz;
        }
        if (hz > 0) applyRateNow();
        placeLayer();
        draw();
        refreshControls();
        post(() -> {
            if (source != link) return;
            panelKnown = true;
            keepScreenOn(panelOn);
            reconcileGuestLock();
        });
    }

    /** Whether iOS's screen is on (its side button, Auto-Lock). */
    boolean isPanelOn() {
        return panelOn;
    }

    /**
     * While iOS's screen is on, Android's stays on; when iOS turns its screen off (Auto-Lock,
     * the side button), Android's own screen timeout applies again, so the phone does not light
     * a black screen until its battery runs out.
     */
    private void keepScreenOn(boolean on) {
        if (!(getContext() instanceof Activity)) return;
        Activity a = (Activity) getContext();
        Window w = a.getWindow();
        if (on && !a.isInPictureInPictureMode()) {  // (in picture-in-picture it is off)
            w.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        } else {
            w.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
    }

    /** Whether battery saver is on now. */
    private boolean saverOnNow() {
        PowerManager pm = getContext().getSystemService(PowerManager.class);
        return pm != null && pm.isPowerSaveMode();
    }

    /** The rate to ask for now: `requestedHz`, capped at the saver rate (60 Hz) under saver. */
    private int effectiveHz(boolean saver) {
        if (!saver) return requestedHz;
        int hz = Math.round(Gpu.allowedRate(getContext(), true));
        if (hz < 10) hz = 60;
        return requestedHz > 0 ? Math.min(hz, requestedHz) : hz;
    }

    /**
     * iOS draws `hz` times a second at most: this window asks for the mode of the screen that
     * refreshes so (the slowest that is fast enough, of those as large as the one it is in),
     * and the layer of the GPU's pictures for that rate. What the system gives is its to say.
     * Battery saver caps those requests at 60 Hz while it is on and lets them back to
     * the guest's own rate when it goes off (saverObserver); the guest's own beat,
     * set at boot to the capped peak, does not move.
     */
    private void applyRateNow() {
        boolean saver = saverOnNow();
        saverOn = saver;
        applyRate(effectiveHz(saver));
    }

    /** Asks for `hz`: the layer's rate at once, the window's mode on the main thread. */
    private void applyRate(int hz) {
        if (hz <= 0) return;
        DisplayLink.frameRate(this, hz);
        post(() -> {
            Display display = getDisplay();
            if (display == null || !(getContext() instanceof Activity)) return;
            Display.Mode now = display.getMode(), best = null;
            for (Display.Mode m : display.getSupportedModes()) {
                if (m.getPhysicalWidth() != now.getPhysicalWidth() || m.getPhysicalHeight() != now.getPhysicalHeight())
                    continue;
                boolean enough = m.getRefreshRate() > hz - 1, bestEnough = best != null && best.getRefreshRate() > hz - 1;
                if (best == null || (enough && !bestEnough)
                        || (enough == bestEnough && (enough ? m.getRefreshRate() < best.getRefreshRate()
                                                            : m.getRefreshRate() > best.getRefreshRate())))
                    best = m;
            }
            if (best == null) return;
            Window window = ((Activity) getContext()).getWindow();
            WindowManager.LayoutParams attrs = window.getAttributes();
            float rate = best.getRefreshRate();
            if (attrs.preferredDisplayModeId == best.getModeId() && attrs.preferredRefreshRate == rate) return;
            attrs.preferredDisplayModeId = best.getModeId();
            attrs.preferredRefreshRate = rate;
            window.setAttributes(attrs);
        });
    }

    // A disconnect can race the reader's postDelayed, or the view can detach before
    // removeCallbacks. Don't retain the panel; check the connection again on delivery.
    private static final class ReadyRedraw extends WeakReference<PanelView> implements Runnable {
        ReadyRedraw(PanelView panel) { super(panel); }

        @Override
        public void run() {
            PanelView panel = get();
            if (panel == null) return;
            synchronized (panel.lock) {
                if (panel.readyRedraw != this) return;
                panel.readyRedraw = null;
            }
            panel.draw();
            panel.keepMoving();
        }
    }

    @Override
    public void onColorMatrix(PanelLink source, float[] matrix) {
        synchronized (lock) {
            if (link != source) return;
            color.set(matrix);
        }
    }

    @Override
    public void onConnection(PanelLink source, int connection) {
        boolean isConnected = connection != 0;
        ReadyRedraw previous, next;
        synchronized (lock) {
            if (link != source) return;
            previous = readyRedraw;
            next = isConnected ? new ReadyRedraw(this) : null;
            readyRedraw = next;
            long now = SystemClock.uptimeMillis();
            boolean wasUp = up(now);
            if (isConnected && stats != null) stats.connection(android.os.SystemClock.elapsedRealtime());
            connected = isConnected;
            connectedAt = now;
            if (!isConnected) cursorVisible = false;
            if (wasUp) downSince = now;
        }
        // Keep the last guest level across brief panel reconnects; a fresh IDPW updates it.
        // Clearing to -1 here forced Settings prefs / window back to a stale KEY mid-boot.
        if (previous != null) removeCallbacks(previous);
        if (isConnected) {
            int q;
            synchronized (lock) { q = quarterTurns; }
            source.setDisplayQuarterTurns(q);
            postDelayed(next, readyAtLatest);
        }
        if (!isConnected) {
            DisplayLink.cursorPos(this, 0, 0, 0, 0, 0, 0, false);
            // A deferred tap belongs to this connection. Don't complete
            // it on the next desktop if the finger is still down.
            if (mac) post(() -> {
                synchronized (lock) {
                    if (source != link || connected) return;
                }
                cancelContacts(SystemClock.uptimeMillis() * 1000000L);
            });
        }
        // Finger allocation and mouse button state both belong
        // to the UI thread. Don't let a delayed callback reopen input on another link.
        if (Looper.myLooper() == Looper.getMainLooper()) inputConnection(source, connection);
        else post(() -> inputConnection(source, connection));
        draw();
        post(this::keepMoving);
        refreshControls();
    }

    /** Whether iOS's Home Screen is up, its boot screen gone (HomeReady). Any thread. */
    void onReady(boolean isReady, long markerStamp) {
        boolean respringResync = false;
        synchronized (lock) {
            long now = SystemClock.uptimeMillis();
            boolean wasUp = up(now);
            if (isReady && stats != null) stats.home(android.os.SystemClock.elapsedRealtime());
            if (isReady && !ready) {
                readyAt = now;
                framesAtReady = framesSeen = DisplayLink.frames() + linkFrames;
                firstFrameAt = 0;
            } else if (isReady && ready && markerStamp != 0 && markerStamp != readyStamp) {
                // idroid-installd atomically rewrites home-ready on every
                // com.apple.springboard.finishedstartup (respring). SpringBoard starts in
                // portrait until it sees an orientation transition, so re-pulse the
                // tablet's current orientation only when the marker was actually replaced.
                respringResync = true;
                orientationResyncPosted = true;
            }
            if (!isReady) {
                orientationSynced = false;
                orientationSyncedBoot = null;
                orientationResyncPosted = false;
                orientationResyncGen++;
                readyStamp = 0;
            } else if (markerStamp != 0) {
                readyStamp = markerStamp;
            }
            ready = isReady;
            if (wasUp && !up(now)) downSince = now;
        }
        if (respringResync) {
            removeCallbacks(orientationResync);
            postDelayed(orientationResync, 600);
        }
        draw();
        post(this::keepMoving);
        refreshControls();
    }

    private void inputConnection(PanelLink source, int connection) {
        if (link != source) return;
        if (connection != 0 && !source.beginInput(connection)) return;
        if (vision != null) {
            cancelVisionInput();
            removeCallbacks(visionCheck);
            if (connection != 0 && !visionSceneStarted) {
                visionFirstFrame = visionChromeAt = 0;
                post(visionCheck);
            }
        }
        mouseHasLast = false;
        mouseButtons = 0;
        // A press that began on the splash stays suppressed when the connection opens.
        if (connection == 0) {
            mouseSplashPress = false;
            cancelTvRemote(false);
        }
        stylusPointerId = -1;
        pen.reset();  // a pen's stroke or click was the last connection's
        slots.reset();
        externalTouch.reset();
        rim.reset();  // a finger held was the last connection's: its slot may be another's now
        waking = false;
        wakingPressed = false;
        if (!watch && !mac && vision == null) {
            mice.connect(connection != 0);
            updateMouseCapture();
        }
    }

    // Main thread, once per half second during startup only. SurfBoard
    // sometimes starts a session with no window open. Ask for Home once
    // after the chrome and compositor are running, never on a normal resume.
    private void checkVisionScene() {
        boolean hasFrame;
        synchronized (lock) {
            if (!connected || failed || visionSceneStarted || link == null) return;
            hasFrame = visionHasFrame();
        }
        if (hasFrame) {
            long now = SystemClock.uptimeMillis();
            if (visionFirstFrame == 0) visionFirstFrame = now;
            java.io.File dir = new java.io.File(Kernel.home(getContext()), ".ikernel-shm");
            java.io.File launcher = new java.io.File(dir, "vision-launcher");
            // Custom programs and a missing marker must still show their frames.
            if (launcher.isFile() || now - visionFirstFrame >= 30000) {
                visionSceneStarted = true;
                // Backboard can be presenting black while the launcher
                // compiles its first scene. Don't cover a fast guest or
                // make input wait for a fixed boot delay.
                if (visionCold && visionHint != null) {
                    visionCold = false;
                    visionHint.setVisibility(VISIBLE);
                    postDelayed(visionHideHint, 20000);
                }
                draw();
                keepMoving();
                return;
            }
            if (visionChromeAt == 0 && new java.io.File(dir, "vision-chrome").isFile())
                visionChromeAt = now;
            if (visionChromeAt > 0 && now - visionChromeAt >= 8000 && hasWindowFocus()) {
                visionChromeAt = -1;
                try {
                    if (new java.io.File(dir, "vision-requested").createNewFile() && !launcher.isFile())
                        link.keyPair(PanelLink.PAGE_CONSUMER, PanelLink.USAGE_HOME, true, PanelLink.USAGE_HOME, false);
                } catch (java.io.IOException e) {
                    android.util.Log.w("iDroidPanel", "Cannot record Home request", e);
                }
            }
        }
        postDelayed(visionCheck, 500);
    }

    // ---- touches ----

    private final ScrollPacing scroll = new ScrollPacing();
    private VelocityTracker velocity;

    private void endFling() {
        DisplayLink.fling(this, false);
        if (velocity != null) velocity.recycle();
        velocity = null;
    }

    // Pace single-finger scrolling past touch slop. Drag pacing expires when the
    // finger stops moving. Never delay a new touch behind a previous fling.
    private void trackScroll(MotionEvent e) {
        if (mac || watch || !DisplayLink.LOADED || Build.VERSION.SDK_INT < 31) return;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            if (velocity != null) velocity.recycle();
            DisplayLink.press(this, !saverOn && hasWindowFocus() ? requestedHz : 0);
            velocity = VelocityTracker.obtain();
            scroll.down(e.getX(), e.getY(), ViewConfiguration.get(getContext()).getScaledTouchSlop());
        } else if (action == MotionEvent.ACTION_CANCEL || action == MotionEvent.ACTION_POINTER_DOWN) {
            endFling();
        }
        if (velocity == null) return;
        velocity.addMovement(e);
        if (action == MotionEvent.ACTION_MOVE) {
            if (scroll.move(e.getX(), e.getY(), e.getEventTime())
                    && !saverOn && requestedHz >= 90 && hasWindowFocus())
                DisplayLink.drag(this, requestedHz);
        } else if (action == MotionEvent.ACTION_UP) {
            ViewConfiguration config = ViewConfiguration.get(getContext());
            velocity.computeCurrentVelocity(1000);
            double speed = Math.hypot(velocity.getXVelocity(), velocity.getYVelocity());
            DisplayLink.fling(this, scroll.fling(e.getX(), e.getY(), e.getEventTime(), speed,
                    config.getScaledMinimumFlingVelocity()));
            velocity.recycle();
            velocity = null;
        }
    }

    /** When a touch sample was taken, on the monotonic clock: what iOS takes a finger's speed from. */
    static long timeOf(MotionEvent e) {
        return android.os.Build.VERSION.SDK_INT >= 34 ? e.getEventTimeNanos() : e.getEventTime() * 1000000L;
    }

    static long timeOf(MotionEvent e, int h) {
        return android.os.Build.VERSION.SDK_INT >= 34 ? e.getHistoricalEventTimeNanos(h) : e.getHistoricalEventTime(h) * 1000000L;
    }

    /**
     * Of a finger's first sample: the top or bottom edge where it came down this close to it.
     * iOS goes Home, opens Control Center and so on only for a finger that comes in over the
     * edge, as an iPhone's glass reports one: at its rim (ikernel takes 2 mm of the panel for
     * that). Android's screens report a finger's first contact further in: an S25 Ultra 50 to
     * 65 px of 3120 above the bottom, 3 mm, and iOS took the swipe Home that began there for
     * one on the content. How far in depends on the glass, not on iOS's panel, so the band is
     * in mm of this screen. iOS draws controls in that band too (the Home Screen's edit mode
     * has its buttons beside the clock, #2525), so a finger there is held until it shows
     * whether it swipes in or taps (RimTouch), and only a swipe is taken to the edge.
     */
    private float atRim(float py) {
        if (mac) return py;
        android.util.DisplayMetrics m = getResources().getDisplayMetrics();
        float dpi = m.ydpi >= 100 && m.ydpi <= 1000 ? m.ydpi : m.densityDpi;  // some report no ydpi
        float band = RIM_MM / 25.4f * dpi;
        synchronized (lock) {
            if (nativeSizeLayout) {
                return PhoneDisplay.snapToHostRim(py, getHeight(), screen.top, screen.bottom, band);
            }
            // An iPad's panel ends in the middle of this screen, with nothing of the glass's
            // edge about it: a finger comes down there where it is, on the Dock, and only an
            // edge of the panel that is this screen's own (the panel made larger) is a rim.
            boolean bottomRim = zoomButton == null || screen.bottom >= getHeight() - band;
            boolean topRim = zoomButton == null || screen.top <= band;
            if (bottomRim && py >= screen.bottom - band) return screen.bottom;
            if (topRim && py <= screen.top + band) return screen.top;
            return py;
        }
    }

    /** Maps each sample directly into this finger's portrait panel coordinates. */
    private void send(long nanos, int finger, int phase, float px, float py) {
        float u, v;
        int q;
        synchronized (lock) {
            if (mac && externalHolder != null) {
                int vw = getWidth(), vh = getHeight();
                if (vw <= 0 || vh <= 0) return;
                float panelAspect = screen.width() > 0 && screen.height() > 0
                        ? screen.width() / screen.height() : defaultAspect;
                u = clamp01(ExternalTrackpad.normalizeX(px, vw, vh, panelAspect));
                v = clamp01(ExternalTrackpad.normalizeY(py, vw, vh, panelAspect));
                q = 0;
            } else {
                float sw = screen.width(), sh = screen.height();
                u = sw > 0f ? clamp01((px - screen.left) / sw) : 0.5f;
                v = sh > 0f ? clamp01((py - screen.top) / sh) : 0.5f;
                q = quarterTurns;
            }
        }
        switch (q & 3) {
            case 1:  slots.fingerX[finger] = 1f - v; slots.fingerY[finger] = u;      break;
            case 2:  slots.fingerX[finger] = 1f - u; slots.fingerY[finger] = 1f - v; break;
            case 3:  slots.fingerX[finger] = v;      slots.fingerY[finger] = 1f - u; break;
            default: slots.fingerX[finger] = u;      slots.fingerY[finger] = v;      break;
        }
        link.touch(nanos, finger, phase, slots.fingerX[finger], slots.fingerY[finger], touchMode != MacTouchMode.TOUCHSCREEN);
    }

    // ---- Android's back ----
    //
    // iOS has no back key: its back is the swipe in from the left edge (a navigation stack
    // pops, Safari goes back a page). Android's back gesture from the left edge becomes that
    // swipe as it happens (MainActivity passes on the system's progress), so the page follows
    // the finger. A back with no gesture to follow (the button) does nothing.

    /**
     * A back gesture begins from the left edge, the finger at (touchX, touchY) on this view.
     * False if there is no iOS on the panel to take it.
     */
    boolean backStart(float touchX, float touchY) {
        return backStart(touchX, touchY, false);
    }

    /**
     * A back gesture begins from the left or the right edge, the finger at (touchX, touchY)
     * on this view. False if there is no iOS on the panel to take it.
     */
    boolean backStart(float touchX, float touchY, boolean fromRight) {
        if (!showsIos()) return false;
        endFling();
        long now = SystemClock.uptimeMillis() * 1000000L;
        reconcileStaleStylus(now, false);
        return slots.backStart(now, panelX(touchX), panelY(touchY), fromRight);
    }

    private void sendBackTouch(int finger, int phase, float u, float v) {
        int q;
        synchronized (lock) { q = quarterTurns; }
        float px, py;
        switch (q & 3) {
            case 1:  px = 1f - v; py = u;      break;
            case 2:  px = 1f - u; py = 1f - v; break;
            case 3:  px = v;      py = 1f - u; break;
            default: px = u;      py = v;      break;
        }
        link.touch(0, finger, phase, px, py, false);
    }

    /** The finger moved: as far from the panel's left edge as it is from the edge it came in at. */
    void backMove(float touchX, float touchY) {
        slots.backMove(panelX(touchX), panelY(touchY));
    }

    /**
     * A right-edge back gesture mapped to iOS's interactive bottom-edge Home swipe (API 34+).
     * {@code touchX} is in this view's coordinates (or {@code Float.NaN} when absent).
     */
    boolean homeStart(float touchX, float progress) {
        if (!showsIos()) return false;
        endFling();
        if (!mac && !watch && DisplayLink.LOADED && Build.VERSION.SDK_INT >= 31) {
            DisplayLink.press(this, !saverOn && hasWindowFocus() ? requestedHz : 0);
        }
        long now = SystemClock.uptimeMillis() * 1000000L;
        reconcileStaleStylus(now, false);
        return slots.homeStart(now, homeLift(touchX, progress));
    }

    /** Updates the interactive bottom-edge Home swipe as Android reports right-edge progress. */
    void homeMove(float touchX, float progress) {
        if (!mac && !watch && DisplayLink.LOADED && Build.VERSION.SDK_INT >= 31
                && !saverOn && requestedHz >= 90 && hasWindowFocus()) {
            DisplayLink.drag(this, requestedHz);
        }
        slots.homeMove(homeLift(touchX, progress));
    }

    private float homeLift(float touchX, float progress) {
        int vw = getWidth(), vh = getHeight();
        float h;
        synchronized (lock) { h = screen.height() > 0f ? screen.height() : vh; }
        return TouchSlots.homeLift(touchX, vw, h, progress);
    }

    /**
     * The gesture ends: committed, the finger flicks on past halfway (whatever Android
     * decided, iOS decides again from where the finger leaves and how fast); cancelled, it
     * goes back to the edge, and the page with it.
     */
    void backEnd(boolean commit) {
        slots.backEnd(commit);
    }

    void appSwitcher() {
        if (!showsIos() || !slots.isEmpty()) return;
        endFling();
        final int id = slots.nextSwitcherId();
        final int f = slots.fingerOf(id, true);
        if (f < 0) return;
        slots.fingerX[f] = 0.5f;
        slots.fingerY[f] = 1f;
        link.touch(System.nanoTime(), f, PanelLink.DOWN, slots.fingerX[f], slots.fingerY[f], false);
        for (int i = 1; i <= 28; i++) {
            float remaining = 1f - i / 28f;
            final float y = 0.62f + 0.38f * remaining * remaining;
            postDelayed(() -> {
                if (!slots.matches(f, id)) return;
                slots.fingerY[f] = y;
                link.touch(System.nanoTime(), f, PanelLink.MOVE, slots.fingerX[f], y, false);
            }, i * 16L);
        }
        postDelayed(() -> {
            if (!slots.matches(f, id)) return;
            link.touch(System.nanoTime(), f, PanelLink.UP, slots.fingerX[f], slots.fingerY[f], false);
            slots.release(f);
        }, 28 * 16L + 300);
    }

    void home() {
        if (!showsIos()) return;
        if (vision != null) {
            dismissVisionHint();
            cancelVisionInput();
        }
        if (remote != null) {
            tvPress(TvRemote.HOME);
            return;
        }
        if (!mac && !watch && DisplayLink.LOADED && Build.VERSION.SDK_INT >= 31) {
            DisplayLink.press(this, !saverOn && hasWindowFocus() ? requestedHz : 0);
        }
        link.keyPair(PanelLink.PAGE_CONSUMER, PanelLink.USAGE_HOME, true, PanelLink.USAGE_HOME, false);
    }

    /** iOS is on the panel, to take a back gesture. */
    boolean showsIos() {
        if (link == null || !panelOn || waking) return false;
        synchronized (lock) {
            return connected && splashStart == 0 && (vision == null || up(SystemClock.uptimeMillis()));
        }
    }

    private float panelX(float px) {
        synchronized (lock) {
            float w = screen.width();
            return w > 0f ? Math.max(0f, Math.min(1f, (px - screen.left) / w)) : 0.5f;
        }
    }

    private float panelY(float py) {
        synchronized (lock) {
            float h = screen.height();
            return h > 0f ? Math.max(0f, Math.min(1f, (py - screen.top) / h)) : 0.5f;
        }
    }

    static final int EDGE_NONE = 0, EDGE_LEFT = 1, EDGE_RIGHT = 2;
    /** How far from a side edge a finger comes down for Android's back gesture, at most. */
    private static final float BACK_EDGE_DP = 64f;
    private float downX = -1;  // main thread: where the touch under way came down, -1: none
    private int takenEdge;     // main thread: see takenEdge()

    /**
     * Before Android 14 a back says nothing of its gesture. But the gesture begins as a touch
     * of this view's, which Android takes away (ACTION_CANCEL) once it sees a back in it: where
     * that touch came down says the edge.
     */
    private void noteEdge(MotionEvent e) {
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            downX = e.getX();
            takenEdge = EDGE_NONE;
        } else if (action == MotionEvent.ACTION_UP) {
            downX = -1;
        } else if (action == MotionEvent.ACTION_CANCEL && downX >= 0) {
            float edge = Math.min(getWidth() / 4f, BACK_EDGE_DP * getResources().getDisplayMetrics().density);
            takenEdge = downX <= edge ? EDGE_LEFT : downX >= getWidth() - edge ? EDGE_RIGHT : EDGE_NONE;
            downX = -1;
        }
    }

    /**
     * The side edge at which the last touch came down, if Android took that touch away and none
     * has come down since (EDGE_NONE otherwise): the edge of the back gesture that ends now.
     * Asked once: the answer is forgotten.
     */
    int takenEdge() {
        int edge = takenEdge;
        takenEdge = EDGE_NONE;
        return edge;
    }

    void reloadMacPrefs() {
        if (mac) naturalScroll = MacDesktop.effectiveNaturalScroll(MacDesktopPrefs.load(getContext()));
    }

    static boolean isMouseEvent(MotionEvent e) {
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)
                || e.isFromSource(InputDevice.SOURCE_TOUCHPAD)) return true;
        return e.getPointerCount() > 0 && e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE;
    }

    /** A touchpad's two-finger scroll as Android 14 and later deliver it (TouchpadScroll). */
    private static boolean twoFingerSwipe(MotionEvent e) {
        return Build.VERSION.SDK_INT >= 34
                && e.getClassification() == MotionEvent.CLASSIFICATION_TWO_FINGER_SWIPE;
    }

    private static int mouseButtonMask(MotionEvent e) {
        int s = e.getButtonState();
        int mask = 0;
        if ((s & MotionEvent.BUTTON_PRIMARY) != 0) mask |= 1;
        if ((s & MotionEvent.BUTTON_SECONDARY) != 0) mask |= 2;
        if ((s & MotionEvent.BUTTON_TERTIARY) != 0) mask |= 4;
        if ((s & MotionEvent.BUTTON_BACK) != 0) mask |= 8;
        if ((s & MotionEvent.BUTTON_FORWARD) != 0) mask |= 16;
        return mask;
    }

    /** Routes physical mouse and PC trackpad MotionEvents in macOS mode to host pointer/scroll packets. */
    boolean handleMouseEvent(MotionEvent e, int viewW, int viewH, boolean fromExternal) {
        if (!mac || link == null || !(isMouseEvent(e) || penMouse(e))) return false;
        int action = e.getActionMasked();
        if (touchMode == MacTouchMode.MOUSE) {
            if (action != MotionEvent.ACTION_HOVER_EXIT) {
                menuBar.cancel();
                if (touchMouse.active()) cancelContacts(timeOf(e));
            }
        } else menuBar.restore();
        synchronized (lock) {
            if (splashStart != 0) {
                if (up(SystemClock.uptimeMillis()) && splashFade == 0 && action == MotionEvent.ACTION_DOWN) {
                    splashFade = SystemClock.uptimeMillis();
                    post(this::keepMoving);
                }
                // A press that ends while the splash still shows is over: the desktop's next
                // press is its own, even with no hover between them.
                if (action == MotionEvent.ACTION_DOWN) mouseSplashPress = true;
                else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) mouseSplashPress = false;
                return true;
            }
        }
        if (mouseSplashPress) {
            // The press began on the splash: held through the fade, its moves and release are
            // not the desktop's (a click or drag there nobody aimed). Hover means it has ended.
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                mouseSplashPress = false;
                return true;
            }
            if (action == MotionEvent.ACTION_HOVER_ENTER || action == MotionEvent.ACTION_HOVER_MOVE
                    || action == MotionEvent.ACTION_HOVER_EXIT) {
                mouseSplashPress = false;
            } else if (action != MotionEvent.ACTION_SCROLL) {
                return true;
            }
        }
        if (twoFingerSwipe(e)) {
            // A touchpad's two-finger scroll is one fake finger (TouchpadScroll). It comes down
            // where Android's pointer is, which the swipe does not move: the Mac's pointer goes
            // there first, as for a wheel below, and stays. Each move's distance is the Mac's
            // wheel, a batch as one packet: the packet has no time of its own. A cancel ends
            // the fake finger as it ends any other.
            if (action == MotionEvent.ACTION_DOWN) {
                mouseHasLast = false;
                updateMousePointer(e, viewW, viewH, fromExternal, mouseButtons);
                return true;
            }
            if (action == MotionEvent.ACTION_MOVE) {
                float dy = 0f, dx = 0f;
                for (int h = 0; h < e.getHistorySize(); h++) {
                    dy = TouchpadScroll.add(dy,
                            e.getHistoricalAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE, h));
                    dx = TouchpadScroll.add(dx,
                            e.getHistoricalAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE, h));
                }
                dy = TouchpadScroll.add(dy, e.getAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE));
                dx = TouchpadScroll.add(dx, e.getAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE));
                if (dy != 0f || dx != 0f) link.wheel(TouchpadScroll.wheel(dy), TouchpadScroll.wheel(dx));
                return true;
            }
            if (action == MotionEvent.ACTION_UP) return true;
        }
        if (action == MotionEvent.ACTION_SCROLL) {
            float vy = e.getAxisValue(MotionEvent.AXIS_VSCROLL);
            float hx = e.getAxisValue(MotionEvent.AXIS_HSCROLL);
            if (vy != 0f || hx != 0f) {
                // A wheel may arrive before the first hover, or after a
                // trackpad moved the guest cursor. The wheel packet itself
                // has no position. Do not turn a relative pad into a mouse
                // or release a held button on a buttonless scroll event.
                if (e.isFromSource(InputDevice.SOURCE_MOUSE)
                        && e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) {
                    // A relative device or a different panel can move the
                    // guest cursor without changing our last mouse position.
                    mouseHasLast = false;
                    updateMousePointer(e, viewW, viewH, fromExternal, mouseButtons);
                }
                // Android reports positive up/right. On the Mac pointer service
                // positive wheel events advance the document down/right.
                float sign = naturalScroll ? 1f : -1f;
                link.wheel(vy * 3.0f * sign, -hx * 3.0f * sign);
            }
            return true;
        }
        if (action == MotionEvent.ACTION_HOVER_EXIT) {
            mouseHasLast = false;
            return true;
        }
        if (action == MotionEvent.ACTION_CANCEL) {
            mouseHasLast = false;
            if (penMouse(e)) penButtons(e);  // the pen's stroke ends here too (PenState.tip)
            if (mouseButtons != 0) {
                mouseButtons = 0;
                link.pointer(timeOf(e), 0, 0, 0f, 0f);
            }
            return true;
        }
        if (penMouse(e)) penButtonClick(e, action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE);
        updateMousePointer(e, viewW, viewH, fromExternal, penMouse(e) ? penButtons(e) : mouseButtonMask(e));
        return true;
    }

    /** A pen over a system that takes no Apple Pencil, as a mouse (penMouse). */
    private boolean penMouse(MotionEvent e) {
        return penMouse && e.getPointerCount() > 0 && isStylus(e, 0);
    }

    /** The pen's button, on either of Android's two stylus buttons. */
    private static boolean penButton(MotionEvent e) {
        return (e.getButtonState() & (MotionEvent.BUTTON_STYLUS_PRIMARY | MotionEvent.BUTTON_STYLUS_SECONDARY)) != 0;
    }

    /** A Mac's pen as a mouse's buttons, while its tip is down (PenState.tip); its pointer is the first. */
    private int penButtons(MotionEvent e) {
        int id = e.getPointerId(0);
        PenState.Tip tip;
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN: tip = PenState.Tip.DOWN; break;
            case MotionEvent.ACTION_MOVE: tip = PenState.Tip.MOVE; break;
            case MotionEvent.ACTION_UP: tip = PenState.Tip.UP; break;
            case MotionEvent.ACTION_CANCEL: tip = PenState.Tip.CANCEL; break;
            case MotionEvent.ACTION_POINTER_DOWN: tip = PenState.Tip.OTHER_DOWN; break;
            case MotionEvent.ACTION_POINTER_UP:  // the pen's own lift, or another contact's
                tip = e.getActionIndex() == 0 ? PenState.Tip.UP : PenState.Tip.OTHER_UP;
                break;
            default: return 0;
        }
        return pen.tip(tip, id, penButton(e));
    }

    /**
     * iOS's pointer to where the pen is over the panel (an absolute position, turned as touches
     * are), with `buttons` held: an iPhone's pointer follows a hovering pen as it does a mouse.
     */
    private void penPointer(MotionEvent e, int i, int buttons) {
        float px = e.getX(i), py = e.getY(i);
        if (!Float.isFinite(px) || !Float.isFinite(py)) return;
        float u, v;
        int q;
        synchronized (lock) {
            float sw = screen.width(), sh = screen.height();
            if (sw <= 0f || sh <= 0f) return;
            u = clamp01((px - screen.left) / sw);
            v = clamp01((py - screen.top) / sh);
            q = quarterTurns & 3;
        }
        float x, y;
        switch (q) {
            case 1:  x = 1f - v; y = u;      break;
            case 2:  x = 1f - u; y = 1f - v; break;
            case 3:  x = v;      y = 1f - u; break;
            default: x = u;      y = v;      break;
        }
        link.pointer(timeOf(e), buttons, PanelLink.POINTER_ABSOLUTE, x, y);
    }

    private void updateMousePointer(MotionEvent e, int viewW, int viewH, boolean fromExternal, int buttons) {
        // Android can batch a whole drag reversal into one MOVE. As in MacTouchMouse,
        // keep the path and timestamps for the Mac's pointer pacer. Never infer a
        // button transition from history, or replay a hover or wheel as a drag.
        if (buttons != 0 && buttons == mouseButtons && e.getActionMasked() == MotionEvent.ACTION_MOVE
                && e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) {
            for (int h = 0; h < e.getHistorySize(); ++h)
                mouseSample(timeOf(e, h), e.getHistoricalX(0, h), e.getHistoricalY(0, h),
                        viewW, viewH, fromExternal, buttons);
        }
        mouseSample(timeOf(e), e.getX(), e.getY(), viewW, viewH, fromExternal, buttons);
    }

    private void mouseSample(long time, float x, float y, int viewW, int viewH, boolean fromExternal, int buttons) {
        if (!Float.isFinite(x) || !Float.isFinite(y)) return;
        float nx, ny;
        synchronized (lock) {
            if (!ExternalTrackpad.normalizeMouse(x, y, viewW, viewH,
                    externalHolder != null, fromExternal,
                    screen.left, screen.top, screen.width(), screen.height(), mousePosition)) return;
            nx = mousePosition[0];
            ny = mousePosition[1];
        }
        if (!mouseHasLast || nx != mouseLastX || ny != mouseLastY || buttons != mouseButtons) {
            mouseLastX = nx;
            mouseLastY = ny;
            mouseHasLast = true;
            mouseButtons = buttons;
            link.pointer(time, buttons, PanelLink.POINTER_ABSOLUTE, nx, ny);
        }
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent e) {
        if (vision != null && (isMouseEvent(e) || e.getActionMasked() == MotionEvent.ACTION_SCROLL))
            return visionEvent(e);
        if (!watch && !mac && Mouse.motion(e)) return mouseEvent(e, false);
        int action = e.getActionMasked();
        if ((pencil || penMouse) && e.getPointerCount() > 0 && isStylus(e, 0)
                && (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE)) {
            penButtonClick(e, false);  // the pen's button, clicked or held (penButtonClick)
            return true;
        }
        if (action == MotionEvent.ACTION_SCROLL
                || action == MotionEvent.ACTION_HOVER_ENTER
                || action == MotionEvent.ACTION_HOVER_MOVE
                || action == MotionEvent.ACTION_HOVER_EXIT
                || action == MotionEvent.ACTION_BUTTON_PRESS
                || action == MotionEvent.ACTION_BUTTON_RELEASE) {
            if (handleMouseEvent(e, getWidth(), getHeight(), false)) return true;
        }
        return super.onGenericMotionEvent(e);
    }

    private static boolean isStylus(MotionEvent e, int pointerIndex) {
        int tt = e.getToolType(pointerIndex);
        return tt == MotionEvent.TOOL_TYPE_STYLUS || tt == MotionEvent.TOOL_TYPE_ERASER;
    }

    private static float clamp01(float v) {
        return v < 0f ? 0f : (v > 1f ? 1f : v);
    }

    private void sendStylusSample(long nanos, int phase, boolean inRange, boolean touching,
                                  MotionEvent e, int i, int historyIndex) {
        float px = historyIndex < 0 ? e.getX(i) : e.getHistoricalX(i, historyIndex);
        float py = historyIndex < 0 ? e.getY(i) : e.getHistoricalY(i, historyIndex);
        float pressure = historyIndex < 0 ? e.getPressure(i) : e.getHistoricalPressure(i, historyIndex);
        float tiltRad = historyIndex < 0
                ? e.getAxisValue(MotionEvent.AXIS_TILT, i)
                : e.getHistoricalAxisValue(MotionEvent.AXIS_TILT, i, historyIndex);
        float orientRad = historyIndex < 0
                ? e.getAxisValue(MotionEvent.AXIS_ORIENTATION, i)
                : e.getHistoricalAxisValue(MotionEvent.AXIS_ORIENTATION, i, historyIndex);
        float u, v;
        int q;
        synchronized (lock) {
            float sw = screen.width(), sh = screen.height();
            u = sw > 0f ? clamp01((px - screen.left) / sw) : 0.5f;
            v = sh > 0f ? clamp01((py - screen.top) / sh) : 0.5f;
            q = quarterTurns & 3;
        }
        float x, y;
        switch (q) {
            case 1:  x = 1f - v; y = u;      break;
            case 2:  x = 1f - u; y = 1f - v; break;
            case 3:  x = v;      y = 1f - u; break;
            default: x = u;      y = v;      break;
        }
        float clampedPressure = clamp01(pressure);
        float halfPi = (float) (Math.PI * 0.5);
        float twoPi = (float) (Math.PI * 2.0);
        float tiltFromVerticalRad = Math.max(0f, Math.min(halfPi, tiltRad));
        float azimuthRad = ((orientRad + (1 + q) * halfPi) % twoPi + twoPi) % twoPi;
        int flags = 0;
        if (inRange) flags |= PanelLink.STYLUS_FLAG_IN_RANGE;
        if (touching) {
            flags |= PanelLink.STYLUS_FLAG_TOUCH;
            stylusX = x;
            stylusY = y;
            pen.noteTipContact();
        }
        if (e.getToolType(i) == MotionEvent.TOOL_TYPE_ERASER) flags |= PanelLink.STYLUS_FLAG_ERASER;
        // The pen's button is no barrel: a Pencil 2 has none, and its click is the double-tap (penButtonClick).
        penButtonClick(e, touching);
        link.stylus(nanos, phase, flags, x, y, clampedPressure, tiltFromVerticalRad, azimuthRad);
    }

    /** A sample of the pen's button, the tip touching or not: its click is penClicked (PenState.button). */
    private void penButtonClick(MotionEvent e, boolean touching) {
        if (link != null && pen.button(e.getEventTime(), penButton(e), touching)) penClicked(e);
    }

    /** Sends an Apple Pencil 2nd-gen double-tap gesture when this panel accepts Pencil input. */
    void triggerPencilDoubleTap(long sampleTimeNs) {
        if (!pencil || link == null || !showsIos() || stylusPointerId >= 0) return;
        if (!pen.allowTap(android.os.SystemClock.uptimeMillis())) return;
        link.stylus(sampleTimeNs, PanelLink.STYLUS_PENCIL_TAP, 0, stylusX, stylusY, 0f, 0f, 0f);
    }

    /** Handles a non-root OPLUS IPeManager stylus click broadcast while enforcing no-contact rules. */
    void onOplusStylusClick(boolean doubleClick, String actionExtra) {
        if (!pencil || link == null || !showsIos()) return;
        long nowMs = android.os.SystemClock.uptimeMillis();
        if (pen.broadcastClick(nowMs, doubleClick, actionExtra, stylusPointerId >= 0)) {
            triggerPencilDoubleTap(nowMs * 1_000_000L);
        }
    }

    /** A click of the pen's button, as PenState.click says: the Pencil's double-tap, or a right click where the pen hovers. */
    private void penClicked(MotionEvent e) {
        switch (pen.click()) {
            case PENCIL_TAP:
                triggerPencilDoubleTap(timeOf(e));
                break;
            case RIGHT_CLICK:
                if (mac) {
                    updateMousePointer(e, getWidth(), getHeight(), false, PenState.RIGHT);
                    updateMousePointer(e, getWidth(), getHeight(), false, 0);
                } else {
                    penPointer(e, 0, PenState.RIGHT);
                    penPointer(e, 0, 0);
                }
                break;
            default:
                break;
        }
    }

    /**
     * Handles Android 14+ standard stylus side-button KeyEvents (KEYCODE_STYLUS_BUTTON_*)
     * as an Apple Pencil double-tap on iPad.
     */
    boolean stylusButtonKey(android.view.KeyEvent e) {
        if (!pencil) return false;
        int code = e.getKeyCode();
        if (code != android.view.KeyEvent.KEYCODE_STYLUS_BUTTON_PRIMARY
                && code != android.view.KeyEvent.KEYCODE_STYLUS_BUTTON_SECONDARY
                && code != android.view.KeyEvent.KEYCODE_STYLUS_BUTTON_TERTIARY
                && code != android.view.KeyEvent.KEYCODE_STYLUS_BUTTON_TAIL) {
            return false;
        }
        int action = e.getAction();
        boolean touching = stylusPointerId >= 0;
        if (action == android.view.KeyEvent.ACTION_DOWN) {
            if (e.getRepeatCount() == 0) pen.keyButton(e.getEventTime(), true, touching);
            return true;
        }
        if (action == android.view.KeyEvent.ACTION_UP) {
            if (e.isCanceled()) {
                pen.cancelKeyButton();
            } else if (pen.keyButton(e.getEventTime(), false, touching)) {
                triggerPencilDoubleTap(e.getEventTime() * 1_000_000L);
            }
            return true;
        }
        return true;
    }

    @Override
    public boolean onHoverEvent(MotionEvent e) {
        if (vision != null) return visionEvent(e);
        if (link == null || mac || !showsIos()) return super.onHoverEvent(e);
        if (e.getPointerCount() <= 0 || !isStylus(e, 0)) return super.onHoverEvent(e);
        android.graphics.Matrix back = null;
        if (hasPoseSource && canPose()) {
            synchronized (lock) {
                if (away) return true;
                if (posed) back = new android.graphics.Matrix(poseBack);
            }
        }
        MotionEvent on = back == null ? e : MotionEvent.obtain(e);
        if (back != null) on.transform(back);
        try {
            if (penMouse) {  // an iPhone: the hovering pen moves iOS's pointer
                penAsMouse(on);
                penButtonClick(on, false);
                int action = on.getActionMasked();
                if (action == MotionEvent.ACTION_HOVER_ENTER || action == MotionEvent.ACTION_HOVER_MOVE)
                    penPointer(on, 0, 0);
                return true;
            }
            switch (on.getActionMasked()) {
                case MotionEvent.ACTION_HOVER_ENTER:
                    sendStylusSample(timeOf(on), PanelLink.STYLUS_HOVER_ENTER, true, false, on, 0, -1);
                    return true;
                case MotionEvent.ACTION_HOVER_MOVE:
                    for (int h = 0; h < on.getHistorySize(); ++h) {
                        sendStylusSample(timeOf(on, h), PanelLink.STYLUS_HOVER_MOVE, true, false, on, 0, h);
                    }
                    sendStylusSample(timeOf(on), PanelLink.STYLUS_HOVER_MOVE, true, false, on, 0, -1);
                    return true;
                case MotionEvent.ACTION_HOVER_EXIT:
                    sendStylusSample(timeOf(on), PanelLink.STYLUS_HOVER_EXIT, false, false, on, 0, -1);
                    return true;
                default:
                    return super.onHoverEvent(e);
            }
        } finally {
            if (on != e) on.recycle();
        }
    }

    private void sendTvTouch(long timeNs, int phase, float x, float y) {
        if (!showsIos()) return;
        PanelLink target = link;
        if (target != null) target.touch(timeNs, 0, phase, x, y, false);
    }

    private final Runnable visionHideHint = this::dismissVisionHint;

    void visionHint(View hint) {
        visionHint = hint;
    }

    private void dismissVisionHint() {
        if (visionHint == null) return;
        removeCallbacks(visionHideHint);
        visionHint.setVisibility(GONE);
    }

    // The headset's virtual desktop has large margins on a phone. Keep the
    // entire display available, with a reading view around the default seat.
    void toggleVisionZoom() {
        if (vision == null || getWidth() == 0 || getHeight() == 0) return;
        dismissVisionHint();
        cancelVisionInput();
        zooming = false;
        synchronized (lock) {
            visionReading = zoom <= 1f;
            zoom = 1f;
            zoomX = zoomY = 0.5f;
        }
        layoutScreen(getWidth(), getHeight());
        draw();
    }

    private void cancelVisionInput() {
        visionFinger = -1;
        vision.cancel();
    }

    // The Android window may be portrait. Both input types use the same
    // fitted guest rectangle as the hardware layer. A down in a bar is
    // ignored, but a drag may leave the picture and still lift at its edge.
    private boolean visionEvent(MotionEvent e) {
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL || !showsIos()) {
            cancelVisionInput();
            return true;
        }
        if (e.getPointerCount() == 0 || action == MotionEvent.ACTION_POINTER_DOWN) return true;
        int index = action == MotionEvent.ACTION_MOVE ? e.findPointerIndex(visionFinger) : e.getActionIndex();
        if (index < 0 || index >= e.getPointerCount()) return true;
        int id = e.getPointerId(index);
        float px = e.getX(index), py = e.getY(index);
        float x, y;
        boolean inside;
        synchronized (lock) {
            if (screen.isEmpty()) return true;
            inside = screen.contains(px, py);
            x = (px - screen.left) / screen.width();
            y = (py - screen.top) / screen.height();
        }
        if (!Float.isFinite(x) || !Float.isFinite(y)) return true;
        switch (action) {
            case MotionEvent.ACTION_HOVER_ENTER:
            case MotionEvent.ACTION_HOVER_MOVE:
                if (inside && visionFinger < 0) vision.hover(x, y);
                break;
            case MotionEvent.ACTION_SCROLL:
                if (inside && visionFinger < 0) {
                    dismissVisionHint();
                    vision.wheel(x, y, e.getAxisValue(MotionEvent.AXIS_VSCROLL));
                }
                break;
            case MotionEvent.ACTION_BUTTON_PRESS:
            case MotionEvent.ACTION_DOWN:
                if (action == MotionEvent.ACTION_BUTTON_PRESS && e.getActionButton() != MotionEvent.BUTTON_PRIMARY)
                    return true;
                if (isMouseEvent(e) && (e.getButtonState() & MotionEvent.BUTTON_SECONDARY) != 0) return true;
                if (!inside || visionFinger >= 0) return true;
                dismissVisionHint();
                visionFinger = id;
                vision.down(x, y);
                break;
            case MotionEvent.ACTION_MOVE:
                if (id == visionFinger) vision.move(x, y);
                break;
            case MotionEvent.ACTION_BUTTON_RELEASE:
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                if (action == MotionEvent.ACTION_BUTTON_RELEASE && e.getActionButton() != MotionEvent.BUTTON_PRIMARY)
                    return true;
                if (id == visionFinger) {
                    visionFinger = -1;
                    vision.up(x, y);
                }
                break;
            default:
                break;
        }
        return true;
    }

    /** An external USB touchscreen, not the glass of this phone. */
    static boolean isExternalTouchscreen(MotionEvent e) {
        if (e == null || !e.isFromSource(android.view.InputDevice.SOURCE_TOUCHSCREEN) || isMouseEvent(e)) return false;
        android.view.InputDevice device = e.getDevice();
        return device != null && Build.VERSION.SDK_INT >= 29 && device.isExternal();
    }

    /**
     * Sends a contact from the touchscreen of the presentation display straight to macOS.
     *
     * <p>The phone's own screen remains the trackpad, including while this path is in use. These
     * contacts go as native touchscreen samples, so macOS sees a direct touch on its display
     * instead of relative pointer motion. The touchscreen may deliver its events to the
     * presentation window, or the platform may route them to this phone's window; both are
     * accepted and normalized by the window that actually received them.
     */
    boolean handleExternalTouch(MotionEvent e, int viewW, int viewH, boolean fromExternal) {
        if (!mac || e == null || viewW <= 0 || viewH <= 0) return false;
        if (!e.isFromSource(android.view.InputDevice.SOURCE_TOUCHSCREEN) || isMouseEvent(e)) return false;
        if (!fromExternal) {
            boolean elsewhere;
            synchronized (lock) { elsewhere = externalHolder != null; }
            if (!elsewhere || !isExternalTouchscreen(e)) return false;
        }
        if (link == null) return true;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) requestUnbufferedDispatch(e);
        if (handlePowerTouch(e)) return true;
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int i = e.getActionIndex();
                externalPoint(e, i, -1, fromExternal, viewW, viewH);
                if (action == MotionEvent.ACTION_DOWN) {
                    externalTouch.primaryDown(timeOf(e), e.getPointerId(i), externalTouchX, externalTouchY,
                            externalTouchSink);
                } else {
                    externalTouch.down(timeOf(e), e.getPointerId(i), externalTouchX, externalTouchY,
                            externalTouchSink);
                }
                break;
            }
            case MotionEvent.ACTION_MOVE:
                for (int h = 0; h <= e.getHistorySize(); ++h) {
                    boolean last = h == e.getHistorySize();
                    long at = last ? timeOf(e) : timeOf(e, h);
                    for (int i = 0; i < e.getPointerCount(); ++i) {
                        externalPoint(e, i, last ? -1 : h, fromExternal, viewW, viewH);
                        externalTouch.move(at, e.getPointerId(i), externalTouchX, externalTouchY,
                                externalTouchSink);
                    }
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int i = e.getActionIndex();
                externalPoint(e, i, -1, fromExternal, viewW, viewH);
                externalTouch.up(timeOf(e), e.getPointerId(i), externalTouchX, externalTouchY,
                        (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0, externalTouchSink);
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                externalTouch.cancelAll(timeOf(e), externalTouchSink);
                break;
            default:
                break;
        }
        return true;
    }

    /** One sample of an external touchscreen in the panel's normalized coordinates. */
    private void externalPoint(MotionEvent e, int pointer, int history, boolean fromExternal,
                               int viewW, int viewH) {
        float px = history < 0 ? e.getX(pointer) : e.getHistoricalX(pointer, history);
        float py = history < 0 ? e.getY(pointer) : e.getHistoricalY(pointer, history);
        synchronized (lock) {
            if (fromExternal && screen.width() > 0 && screen.height() > 0) {
                externalTouchX = (px - screen.left) / screen.width();
                externalTouchY = (py - screen.top) / screen.height();
            } else {
                externalTouchX = px / viewW;
                externalTouchY = py / viewH;
            }
        }
    }
    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (vision != null) {
            if (!isMouseEvent(e)) {
                if (e.getActionMasked() == MotionEvent.ACTION_DOWN) zooming = false;
                if (showsIos() && zoomTouch(e)) return true;
            }
            return visionEvent(e);
        }
        if (remote != null) {
            int action = e.getActionMasked();
            synchronized (lock) {
                if (splashStart != 0) {
                    if (up(SystemClock.uptimeMillis()) && splashFade == 0 && action == MotionEvent.ACTION_DOWN) {
                        splashFade = SystemClock.uptimeMillis();
                        post(this::keepMoving);
                    }
                    return true;
                }
            }
            // A dark panel (tvOS put its display to sleep): the touch that finds it so presses
            // the power button to wake it, instead of being dropped silently by showsIos().
            if (action == MotionEvent.ACTION_DOWN && !panelOn) {
                waking = true;
                refreshControls();
                wakingPressed = link != null && !lockGate.wantsAwake();
                if (wakingPressed) link.key(PanelLink.USAGE_POWER, true);
            }
            if (waking) {
                if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                    waking = false;
                    refreshControls();
                    if (wakingPressed && link != null) link.key(PanelLink.USAGE_POWER, false);
                    wakingPressed = false;
                }
                return true;
            }
            if (action == MotionEvent.ACTION_DOWN) {
                requestUnbufferedDispatch(e);
                flushTvTapRelease();
            }
            int idx = (action == MotionEvent.ACTION_POINTER_DOWN || action == MotionEvent.ACTION_POINTER_UP)
                    ? e.getActionIndex() : 0;
            int ptrCount = e.getPointerCount();
            if (action == MotionEvent.ACTION_MOVE) {
                if (ptrCount == 1) {
                    int pid0 = e.getPointerId(0);
                    for (int h = 0, n = e.getHistorySize(); h < n; h++) {
                        remote.touch(MotionEvent.ACTION_MOVE, timeOf(e, h), pid0, 1,
                                e.getHistoricalX(0, h), e.getHistoricalY(0, h),
                                e.getHistoricalEventTime(h) - e.getDownTime(),
                                ViewConfiguration.getLongPressTimeout(), this::sendTvTouch, this::tvKey);
                    }
                } else {
                    for (int p = 0; p < ptrCount; p++) {
                        remote.trackPointer(e.getPointerId(p), e.getX(p), e.getY(p));
                    }
                }
            }
            int key = remote.touch(action, timeOf(e), e.getPointerId(idx), ptrCount,
                    e.getX(idx), e.getY(idx),
                    e.getEventTime() - e.getDownTime(), ViewConfiguration.getLongPressTimeout(),
                    this::sendTvTouch, this::tvKey);
            syncTvHold();
            // Let the remote see POINTER_DOWN first so it cancels the active indirect touch.
            // Once zoom crosses the shared slop threshold, zoomTouch() suppresses remote taps/holds
            // exclusively until all fingers lift.
            boolean elsewhere;
            synchronized (lock) { elsewhere = externalHolder != null; }
            if (!elsewhere) {
                if (remote.isHoldingKey()) {
                    tvZoom.reset();
                } else {
                    zoomTouch(e);
                }
            }
            if (key != 0 && showsIos()) tvPress(key);
            return true;
        }
        if (mac && handleExternalTouch(e, getWidth(), getHeight(), false)) return true;
        if (!watch && !mac && Mouse.motion(e)) return mouseEvent(e, false);
        if (penMouse && !mac && e.getPointerCount() > 0 && isStylus(e, 0)) {  // an iPhone's pen: its button's clicks
            penAsMouse(e);
            int pa = e.getActionMasked();
            penButtonClick(e, pa == MotionEvent.ACTION_DOWN || pa == MotionEvent.ACTION_MOVE);
        }
        // Each sample of a touch as the screen reports it, not gathered into Android's frames:
        // a frame's batch is handed over as the frame begins, so every move waited for the next
        // frame before iOS could have it, up to a whole refresh, and iOS's own beat found the
        // newest sample that much older.
        if (e.getActionMasked() == MotionEvent.ACTION_DOWN) requestUnbufferedDispatch(e);
        if (mac && handleMouseEvent(e, getWidth(), getHeight(), false)) return true;
        if (mac && e.getActionMasked() == MotionEvent.ACTION_DOWN) mouseHasLast = false;
        noteEdge(e);  // before the pose: the edge is this screen's, not the turned panel's
        android.graphics.Matrix back = null;
        if (hasPoseSource && canPose()) {  // the GPU's layer lies flat, whatever the pose was when it came
            synchronized (lock) {
                if (away) return true;
                if (posed) back = new android.graphics.Matrix(poseBack);
            }
        }
        if (back == null) return touch(e);
        MotionEvent on = MotionEvent.obtain(e);  // where the finger is on the panel as it is turned
        on.transform(back);
        try {
            return touch(on);
        } finally {
            on.recycle();
        }
    }

    // ---- mice ----

    private final MouseState mice = new MouseState(this);
    /** An iPhone's pen as a mouse of its own (MouseState.Device.pen), from its first use, or null. */
    private MouseState.Device penDevice;

    /** iOS on an iPhone draws a pointer only for a connected mouse: the pen joins as one when first used. */
    private void penAsMouse(MotionEvent e) {
        if (!penMouse || mac || (penDevice != null && penDevice.id == e.getDeviceId())) return;
        android.view.InputDevice d = e.getDevice();
        if (d == null) return;
        penDevice = MouseState.Device.pen(d.getId(), d.getVendorId(), d.getProductId(), d.getDescriptor(), d.getName());
        mouseDevicesChanged();
    }

    void mouseDevicesChanged() {
        // Keep Android's cursor for visionEvent and the overlay. Publishing a
        // mouse here would capture it and route relative reports to the guest.
        if (vision != null) return;
        java.util.List<MouseState.Device> devices = Mouse.devices();
        if (penDevice != null) {  // the pen as a mouse while it is there (penAsMouse)
            if (android.view.InputDevice.getDevice(penDevice.id) == null) penDevice = null;
            else devices.add(penDevice);
        }
        mice.devicesChanged(devices);
        updateMouseCapture();
    }

    void mouseFocus(boolean active) {
        mice.focus(active);
        updateMouseCapture();
    }

    private int mouseSlot(int id) {
        int slot = mice.slot(id);
        if (slot >= 0) return slot;
        // The first event may reach the window before the device listener.
        mouseDevicesChanged();
        return mice.slot(id);
    }

    boolean mouseKey(android.view.KeyEvent e) {
        int bit = MouseState.button(e.getSource(), e.getKeyCode(), e.getScanCode());
        if (bit == 0) return false;
        int slot = mouseSlot(e.getDeviceId());
        if (slot < 0) return MouseState.mouseSource(e.getSource());
        if (e.getRepeatCount() == 0 && (e.getAction() == android.view.KeyEvent.ACTION_UP
                || e.getAction() == android.view.KeyEvent.ACTION_DOWN))
            mice.key(e.getEventTime() * 1_000_000L, slot, bit, e.getAction() == android.view.KeyEvent.ACTION_DOWN);
        return true;
    }

    @Override public boolean onCapturedPointerEvent(MotionEvent e) {
        if (watch || mac || vision != null) return false;
        if (e.isFromSource(android.view.InputDevice.SOURCE_TOUCHPAD) && link.gamepad.touch(e)) return true;
        return Mouse.motion(e) && mouseEvent(e, true);
    }

    private boolean mouseEvent(MotionEvent e, boolean captured) {
        if (!mice.active()) return true;
        int slot = mouseSlot(e.getDeviceId());
        if (slot >= 0) Mouse.samples(mice, slot, e, captured);
        return true;
    }

    @Override public void mouseDevice(int slot, MouseState.Device device) {
        link.mouseDevice(slot, device);
        // A keyboard's first real pointer sample can activate its mouse interface.
        if (device != null && !hasPointerCapture() && mice.shouldCapture()) updateMouseCapture();
    }

    @Override public void mouseReport(long nanos, int slot, int buttons, float dx, float dy, float sx, float sy) {
        link.mouseReport(nanos, slot, buttons, dx, dy, sx, sy);
    }

    private void updateMouseCapture() {
        if (!mice.shouldCapture()) {
            if (hasPointerCapture()) releasePointerCapture();
        } else if (!hasPointerCapture() && hasWindowFocus()) {
            setFocusableInTouchMode(true);
            if (requestFocus()) requestPointerCapture();
        }
    }

    @Override public void onPointerCaptureChange(boolean captured) {
        super.onPointerCaptureChange(captured);
        if (captured) updateMouseCapture();
        else mice.reset();
    }

    private boolean touch(MotionEvent e) {
        if (link == null) return false;
        if (handlePowerTouch(e)) return true;
        if (zoomButton != null && !padDesktop() && zoomTouch(e)) return true;
        trackScroll(e);
        if (menuBar != null && touchMode != MacTouchMode.TRACKPAD) {
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN) {
                synchronized (lock) {
                    if (mouseButtons == 0 && menuBar.begin(e, screen, link)) return true;
                }
            } else if (menuBar.follow(e)) return true;
        }
        sendDirect(e);
        return true;
    }

    /**
     * Takes the touch that dismisses the splash or wakes this panel, the same way for the phone's
     * touchscreen and a touchscreen on the presentation display. Returns true if it was consumed.
     */
    private boolean handlePowerTouch(MotionEvent e) {
        int action = e.getActionMasked();
        synchronized (lock) {
            if (splashStart != 0) {  // the animation covers the panel: iOS gets no touch it cannot show
                if (up(SystemClock.uptimeMillis()) && splashFade == 0 && action == MotionEvent.ACTION_DOWN) {
                    splashFade = SystemClock.uptimeMillis();  // iOS is up: one cuts the story short
                    post(this::keepMoving);
                }
                return true;
            }
        }
        // A dark panel (a phone left with its lock screen): the touch that finds it so is the
        // side button, held for as long as the finger is down, and iOS sees no touch of it.
        if (action == MotionEvent.ACTION_DOWN && !panelOn) {
            waking = true;
            refreshControls();
            // An automatic wake is already pressing (returning with the Lock Screen
            // on): a tap's press on top of it would toggle iOS back to sleep.
            wakingPressed = !lockGate.wantsAwake();
            if (wakingPressed) link.key(PanelLink.USAGE_POWER, true);
        }
        if (waking) {
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                waking = false;
                refreshControls();
                if (wakingPressed) link.key(PanelLink.USAGE_POWER, false);
                wakingPressed = false;
            }
            return true;
        }
        return false;
    }

    private void sendDirect(MotionEvent e) {
        if (touchMode != MacTouchMode.MOUSE) {
            sendContacts(e);
        } else if (mouseButtons == 0) {
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN) {
                synchronized (lock) {
                    touchMouse.start(e, screen, link);
                }
            } else touchMouse.follow(e);
        }
    }

    /**
     * Releases any stale pen right-click stroke in place (zero delta, without jumping the pointer
     * to an unrelated finger contact) and cancels any active Apple Pencil contact. When the new
     * gesture itself begins with a stylus tip down, {@link PenState#cancelStroke()} preserves the
     * current barrel-button sample already recorded by {@link #onTouchEvent(MotionEvent)}.
     */
    private void reconcileStaleStylus(long nanos, boolean stylusDown) {
        if (stylusDown ? pen.cancelStroke() : pen.reset()) {
            link.pointer(nanos, 0, 0, 0f, 0f);
        }
        if (stylusPointerId >= 0) {
            link.stylus(nanos, PanelLink.STYLUS_CANCEL, 0, stylusX, stylusY, 0f, 0f, 0f);
            stylusPointerId = -1;
        }
    }

    private void sendContacts(MotionEvent e) {
        int action = e.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
                slots.onPrimaryDown(timeOf(e));
                reconcileStaleStylus(timeOf(e), e.getPointerCount() > 0 && isStylus(e, 0));
                // fall through
            case MotionEvent.ACTION_POINTER_DOWN: {
                int i = e.getActionIndex();
                if (penMouse && isStylus(e, i) && pen.strokeBegins(e.getPointerId(i), penButton(e))) {
                    penPointer(e, i, PenState.RIGHT);  // a right click where the pen is, held to its end
                } else if (!penMouse && isStylus(e, i)) {
                    int pid = e.getPointerId(i);
                    if (stylusPointerId >= 0 && stylusPointerId != pid) {
                        link.stylus(timeOf(e), PanelLink.STYLUS_CANCEL, 0, stylusX, stylusY, 0f, 0f, 0f);
                    }
                    stylusPointerId = pid;
                    sendStylusSample(timeOf(e), PanelLink.STYLUS_DOWN, true, true, e, i, -1);
                } else {
                    int f = slots.fingerOf(e.getPointerId(i), true);
                    if (f >= 0) rim.begin(f, timeOf(e), e.getX(i), e.getY(i), atRim(e.getY(i)),
                            ViewConfiguration.get(getContext()).getScaledTouchSlop(), slots.alone(f));
                }
                break;
            }
            case MotionEvent.ACTION_MOVE:
                // Every sample the system batched, so fast swipes keep their shape, each with
                // its own time and in the order of those: they all arrive in one moment.
                for (int h = 0; h <= e.getHistorySize(); ++h) {
                    boolean last = h == e.getHistorySize();
                    long at = last ? timeOf(e) : timeOf(e, h);
                    for (int i = 0; i < e.getPointerCount(); ++i) {
                        if (pen.rightStroke(e.getPointerId(i))) {
                            if (last) penPointer(e, i, PenState.RIGHT);
                            continue;
                        }
                        if (!penMouse && isStylus(e, i)) {
                            if (stylusPointerId >= 0 && e.getPointerId(i) == stylusPointerId) {
                                sendStylusSample(at, PanelLink.STYLUS_MOVE, true, true, e, i, last ? -1 : h);
                            }
                            continue;
                        }
                        int f = slots.fingerOf(e.getPointerId(i), false);
                        if (f < 0) continue;
                        float x = last ? e.getX(i) : e.getHistoricalX(i, h);
                        float y = last ? e.getY(i) : e.getHistoricalY(i, h);
                        if (rim.move(f, x, y)) send(at, f, PanelLink.MOVE, x, y);
                    }
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int i = e.getActionIndex();
                // Palm rejection can cancel just this pointer while the others keep drawing.
                boolean canceled = (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0;
                if (pen.strokeEnds(e.getPointerId(i))) {
                    penPointer(e, i, 0);
                } else if (!penMouse && isStylus(e, i)) {
                    if (stylusPointerId >= 0 && e.getPointerId(i) == stylusPointerId) {
                        int phase = canceled ? PanelLink.STYLUS_CANCEL : PanelLink.STYLUS_UP;
                        sendStylusSample(timeOf(e), phase, false, false, e, i, -1);
                        stylusPointerId = -1;
                    }
                } else {
                    int f = slots.fingerOf(e.getPointerId(i), false);
                    if (f >= 0) {
                        if (canceled) {
                            if (!rim.cancel(f)) send(timeOf(e), f, PanelLink.CANCEL, e.getX(i), e.getY(i));
                        } else {
                            rim.up(f);  // a held finger's touch-down first: a tap where it was
                            send(timeOf(e), f, PanelLink.UP, e.getX(i), e.getY(i));
                        }
                        slots.release(f);
                    }
                }
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                reconcileStaleStylus(timeOf(e), false);
                slots.cancelPhysical(timeOf(e));
                break;
            default:
                break;
        }
    }
}
