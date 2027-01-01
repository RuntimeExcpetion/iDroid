// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.BitSet;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.atomic.AtomicBoolean;

import moe.shizuku.server.IRemoteProcess;
import moe.shizuku.server.IShizukuService;
import rikka.shizuku.Shizuku;

/**
 * Hands a physical keyboard to the guest whole while the app is in front.
 *
 * <p>Android's window manager keeps some keys from every app: Meta itself and its chords,
 * Alt+Tab, Alt+F4, Ctrl+Space, Print Screen. HarmonyOS adds its own. They never reach
 * {@code dispatchKeyEvent}, so no window flag or capture API can pass them on. Below
 * Android's input reader they are still plain key codes: the helper libidroidkeygrab.so
 * (app/jni/keygrab.c), run as the shell user (Shizuku) or as root (su), takes the
 * keyboards' evdev nodes for itself while asked to and reports their Linux key codes here.
 *
 * <p>A capture session is one stretch of input focus, numbered. The helper grabs for a session
 * when told to and tags every key with the session it was read in; only keys of the current
 * session reach the guest, and ending it (focus lost, the bridge switched, the helper gone)
 * releases in the guest every key the session pressed. Without the person's opt-in, or
 * without Shizuku or root, nothing runs and Android's key events remain the path. The helper
 * exits when the app's end of its stdin closes, and the kernel then hands the keyboards back
 * to Android: a dead app never keeps them.
 */
final class KeyboardCapture {
    private static final String TAG = "iDroid";
    static final String PREF = "capture-keys";

    interface Sink {
        /** A Linux key code (linux/input-event-codes.h) pressed or released, on the main thread. */
        void rawKey(int code, boolean down);
    }

    enum Backend { NONE, SHIZUKU, ROOT }

    /** What Settings shows for the keyboard and its bridge: both rows read this one value. */
    enum Status { OFF, WAITING, SHIZUKU, ROOT }

    // su answers at its own prompt. A helper started through it that reports anything proves
    // root granted, and that is remembered across launches; one that ends without a word was
    // refused, and root is not asked again, by a later launch either, until the person chooses
    // the bridge or turns the opt-in on again.
    private static final String PREF_ROOT_OK = "capture-root-ok";
    private static final String PREF_ROOT_REFUSED = "capture-root-refused";
    private static final CopyOnWriteArraySet<KeyboardCapture> live = new CopyOnWriteArraySet<>();
    private static final CopyOnWriteArraySet<Runnable> statusListeners = new CopyOnWriteArraySet<>();

    private final Context context;
    private final Sink sink;
    private final Handler main = new Handler(Looper.getMainLooper());
    // Main thread only, except active, which the reader checks before posting.
    private boolean focused;     // in front
    private boolean wanted;      // in front and opted in
    private boolean stopped;
    private Helper helper;
    private boolean launching;
    private int launch;          // the launch whose result is still awaited
    private int sessions;        // the last session number handed out
    private volatile int active; // the session whose keys reach the guest; 0 while none
    private final BitSet pressed = new BitSet();  // keys this session pressed in the guest

    private final HostPrivilege.Listener privilege = tier -> main.post(this::reconcile);

    KeyboardCapture(Context context, Sink sink) {
        this.context = context.getApplicationContext();
        this.sink = sink;
        HostPrivilege.addListener(privilege);
        live.add(this);
    }

    /** The person's opt-in (Settings, Navigation and input). */
    static boolean enabled(Context c) {
        return prefs(c).getBoolean(PREF, false);
    }

    /** Main thread. In effect at once: turned off, no helper stays, whatever is in front. */
    static void setEnabled(Context c, boolean on) {
        SharedPreferences.Editor e = prefs(c).edit().putBoolean(PREF, on);
        if (on) e.remove(PREF_ROOT_REFUSED);  // turning it on again is asking again
        e.apply();
        for (KeyboardCapture k : live) k.focus(k.focused);
    }

    /** The person is choosing the bridge in Settings: root may be asked for again. */
    static void bridgeChosen(Context c) {
        prefs(c).edit().remove(PREF_ROOT_REFUSED).apply();
    }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(MacControls.PREFS, Context.MODE_PRIVATE);
    }

    /** Called on the main thread whenever {@link #status} may have changed. */
    static void addStatusListener(Runnable l) { statusListeners.add(l); }

    static void removeStatusListener(Runnable l) { statusListeners.remove(l); }

    private static void rootAnswer(Context c, boolean granted) {
        prefs(c).edit().putBoolean(PREF_ROOT_OK, granted).putBoolean(PREF_ROOT_REFUSED, !granted).apply();
        new Handler(Looper.getMainLooper()).post(() -> {
            for (Runnable l : statusListeners) l.run();
        });
    }

    /**
     * The backend the privileged bridge selects for the keyboard. Shizuku once granted. Root
     * where the bridge is Root, or where it is Auto, Shizuku is not granted and root was
     * authorized before (the bridge's own root, or an earlier keyboard helper through su):
     * Auto never raises a su prompt by itself. Not root again once it was refused.
     */
    static Backend backend(Context c) {
        HostPrivilege.init(c);
        HostPrivilege.Mode mode = HostPrivilege.getMode(c);
        boolean shizuku = mode == HostPrivilege.Mode.SHIZUKU || mode == HostPrivilege.Mode.AUTO;
        if (shizuku && HostPrivilege.isShizukuGranted()) return Backend.SHIZUKU;
        boolean root = mode == HostPrivilege.Mode.ROOT || (mode == HostPrivilege.Mode.AUTO
                && (HostPrivilege.isAutoRootAuthorized() || prefs(c).getBoolean(PREF_ROOT_OK, false)));
        if (root && !prefs(c).getBoolean(PREF_ROOT_REFUSED, false) && HostPrivilege.hasSuBinary()) return Backend.ROOT;
        return Backend.NONE;
    }

    /** Ready only once the backend has worked: Shizuku granted, or root granted at su's prompt. */
    static Status status(Context c) {
        if (HostPrivilege.getMode(c) == HostPrivilege.Mode.OFF) return Status.OFF;
        switch (backend(c)) {
            case SHIZUKU: return Status.SHIZUKU;
            case ROOT: return prefs(c).getBoolean(PREF_ROOT_OK, false) ? Status.ROOT : Status.WAITING;
            default: return Status.WAITING;
        }
    }

    static boolean ready(Context c) {
        Status s = status(c);
        return s == Status.SHIZUKU || s == Status.ROOT;
    }

    /** Main thread: a window of the guest's screen has (or none has any more) the input focus. */
    void focus(boolean focused) {
        this.focused = focused;
        boolean want = focused && enabled(context);
        if (want != wanted) {
            wanted = want;
            endSession();
        }
        reconcile();
    }

    /** Main thread: the activity is going away. */
    void stop() {
        stopped = true;
        wanted = false;
        ++launch;  // a launch still under way closes what it started
        HostPrivilege.removeListener(privilege);
        live.remove(this);
        closeHelper();
    }

    // Make the helper match what is wanted now: the backend Settings selects, or none, holding
    // the active session's grab or none.
    private void reconcile() {
        if (stopped) return;
        Backend selected = enabled(context) ? backend(context) : Backend.NONE;
        if (helper != null && helper.backend != selected) closeHelper();
        if (helper != null) {
            // A broken pipe during session setup may mean su exited before answering (refusal);
            // close the helper without marking it as a user-initiated teardown.
            if (!helper.session(active)) closeHelper(false);
        } else if (wanted && selected != Backend.NONE && !launching) start(selected);
    }

    // The session ends: those keys it pressed are let go, and a new one starts if still wanted.
    // The helper tags every key with the session it was read in, so nothing read before this
    // point can reach the guest afterwards, however late it is reported.
    private void endSession() {
        active = wanted ? ++sessions : 0;
        for (int code = pressed.nextSetBit(0); code >= 0; code = pressed.nextSetBit(code + 1))
            sink.rawKey(code, false);
        pressed.clear();
    }

    private void closeHelper() {
        closeHelper(true);
    }

    private void closeHelper(boolean userInitiated) {
        if (helper != null) {
            if (userInitiated) helper.markUserClosed();
            helper.close();
            helper = null;
        }
        endSession();
    }

    private void start(Backend backend) {
        launching = true;
        int mine = ++launch;
        String exe = new File(context.getApplicationInfo().nativeLibraryDir, "libidroidkeygrab.so").getPath();
        new Thread(() -> {
            Helper h = null;
            try {
                h = backend == Backend.SHIZUKU ? Helper.shizuku(exe, backend) : Helper.root(exe, backend);
            } catch (Throwable t) {
                Log.w(TAG, "Keyboard capture unavailable (" + backend + ")", t);
            }
            Helper started = h;
            main.post(() -> {
                if (mine == launch) launching = false;
                if (started == null) return;
                if (stopped || mine != launch || helper != null) {
                    started.markUserClosed();
                    started.close();
                    return;
                }
                helper = started;
                new Thread(() -> read(started), "idroid-keygrab").start();
                reconcile();
            });
        }, "idroid-keygrab-start").start();
    }

    // Helper lines: "n COUNT" keyboards found, "s N" session N started, "k N CODE VALUE" a key
    // read in session N.
    private void read(Helper h) {
        try {
            try (BufferedReader r = new BufferedReader(new InputStreamReader(h.in, StandardCharsets.US_ASCII))) {
                for (String line; (line = r.readLine()) != null; ) {
                    if (!h.answered) {
                        h.answered = true;
                        if (h.backend == Backend.ROOT) rootAnswer(context, true);
                    }
                    String[] f = line.split(" ");
                    if (f.length != 4 || !f[0].equals("k")) continue;
                    int n = Integer.parseInt(f[1]);
                    if (n != active) continue;  // read in a session already over
                    int code = Integer.parseInt(f[2]);
                    boolean down = f[3].equals("1");
                    main.post(() -> deliver(h, n, code, down));
                }
            } catch (IOException | NumberFormatException e) {
                Log.w(TAG, "Keyboard capture ended", e);
            }
        } finally {
            if (h.backend == Backend.ROOT && !h.answered && !h.userClosed) rootAnswer(context, false);
            // Close stdin and terminate the helper on every reader exit so a broken or
            // malformed stdout stream never leaves keygrab holding EVIOCGRAB.
            h.close();
        }
        main.post(() -> {
            if (helper != h) return;
            helper = null;
            endSession();  // what it pressed must not stay down in the guest
        });
    }

    private void deliver(Helper h, int n, int code, boolean down) {
        if (helper != h || !wanted || n != active) return;
        if (!down && !pressed.get(code)) return;
        pressed.set(code, down);
        sink.rawKey(code, down);
    }

    /** The running helper: its stdin takes commands, its stdout reports keys. */
    private static final class Helper {
        final Backend backend;
        final InputStream in;
        final OutputStream out;
        final Runnable kill;
        volatile boolean answered;
        volatile boolean userClosed;
        private final AtomicBoolean closed = new AtomicBoolean();
        private int sent;  // main thread: the session last asked of it, 0 for released

        Helper(Backend backend, InputStream in, OutputStream out, Runnable kill) {
            this.backend = backend;
            this.in = in;
            this.out = out;
            this.kill = kill;
        }

        static Helper shizuku(String exe, Backend backend) throws Exception {
            IShizukuService service = IShizukuService.Stub.asInterface(Shizuku.getBinder());
            IRemoteProcess p = service.newProcess(new String[] {exe}, null, null);
            return new Helper(backend, new ParcelFileDescriptor.AutoCloseInputStream(p.getInputStream()),
                    new ParcelFileDescriptor.AutoCloseOutputStream(p.getOutputStream()), () -> {
                        try { p.destroy(); } catch (Exception ignored) { }
                    });
        }

        static Helper root(String exe, Backend backend) throws IOException {
            Process p = new ProcessBuilder("su", "-c", exe).start();
            return new Helper(backend, p.getInputStream(), p.getOutputStream(), p::destroy);
        }

        // Main thread. "g N" starts session N, grabbing; "r" ends it, releasing. The helper
        // takes them one at a time, in order, before reading any further key.
        boolean session(int n) {
            if (n == sent) return true;
            try {
                out.write((n != 0 ? "g " + n + "\n" : "r\n").getBytes(StandardCharsets.US_ASCII));
                out.flush();
                sent = n;
                return true;
            } catch (IOException e) {
                Log.w(TAG, "Keyboard capture: helper gone", e);
                return false;
            }
        }

        void markUserClosed() {
            userClosed = true;
        }

        void close() {
            if (!closed.compareAndSet(false, true)) return;
            try { out.close(); } catch (IOException ignored) { }
            kill.run();
        }
    }
}
