// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.ActivityManager;
import android.app.PendingIntent;
import android.app.PictureInPictureParams;
import android.app.RemoteAction;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Process;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.drawable.Icon;
import android.util.Rational;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;

import dev.idroid.panel.ui.Floating;
import dev.idroid.panel.ui.ThemeKt;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.channels.FileLock;
import java.util.function.Supplier;

/** A second panel, in :watch. Never changes the device selected by the main process. */
public final class WatchActivity extends MainActivity {
    static final String AUTO_FLOAT = "float-watch-on-boot";
    static volatile boolean companion;

    public WatchActivity() {
        companion = true;
    }

    @Override protected void attachBaseContext(Context base) {
        WatchSettings.refresh(base);
        super.attachBaseContext(base);
    }

    @Override protected void onResume() {
        WatchSettings.refresh(this);
        super.onResume();
    }

    public static final class KeepAlive extends BackgroundService {
        public KeepAlive() {
            companion = true;
        }
    }

    static boolean available(Context c) {
        return Device.selected(c) == Device.PHONE && Device.PHONE.installed(c) && Device.WATCH.installed(c);
    }

    // Kernel.class serializes callers in each process. A watch boot must not race
    // a switch to standalone watchOS or removal of either firmware in the other.
    static <T> T locked(Context c, Supplier<T> action) {
        try (RandomAccessFile file = new RandomAccessFile(new File(c.getFilesDir(), "watch.lock"), "rw");
             FileLock ignored = file.getChannel().lock()) {
            return action.get();
        } catch (IOException e) {
            throw new IllegalStateException("Cannot lock companion session", e);
        }
    }

    static void retire(Context c) {
        if (companion) return;
        ActivityManager manager = c.getSystemService(ActivityManager.class);
        java.util.List<ActivityManager.RunningAppProcessInfo> processes = manager.getRunningAppProcesses();
        if (processes == null) return;
        for (ActivityManager.RunningAppProcessInfo p : processes) {
            if (p.uid == Process.myUid() && (c.getPackageName() + ":watch").equals(p.processName))
                Process.killProcess(p.pid);
        }
    }

    private static Button control(MainActivity a, int text, int icon) {
        Button button = new Button(a);
        button.setText(text);
        button.setTextColor(Floating.INK);
        button.setTypeface(ThemeKt.typeface(a, 500));
        button.setStateListAnimator(null);
        button.setAllCaps(false);
        button.setTextSize(14);
        float dp = a.getResources().getDisplayMetrics().density;
        int padding = Math.round(10 * dp);
        button.setPadding(padding, 0, padding, 0);
        button.setMinHeight(Math.round(48 * dp));
        button.setCompoundDrawablesRelativeWithIntrinsicBounds(icon, 0, 0, 0);
        button.setCompoundDrawableTintList(ColorStateList.valueOf(Floating.INK));
        button.setCompoundDrawablePadding(Math.round(6 * dp));
        button.setBackground(Floating.button(a, 24));
        return button;
    }

    private LinearLayout controls;

    /** A tap on the compact window opens Android's actions, not the guest's touchscreen. */
    public static final class Crown extends BroadcastReceiver {
        @Override public void onReceive(Context c, Intent intent) {
            MainActivity.pressPipCrown();
        }
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (!focused || controls == null || isFinishing() || isInPictureInPictureMode()
                || !getIntent().getBooleanExtra(AUTO_FLOAT, false)) return;
        getIntent().removeExtra(AUTO_FLOAT);
        if (minimize()) return;
        // An automatic start only happens with no companion running, so this guest was
        // started for the floating window alone. Without it, end the guest instead of
        // leaving a hidden second system running on every boot.
        abandoned = true;  // before the stop, which may take the kernel's lock first
        Context app = getApplicationContext();
        new Thread(() -> Kernel.shutdown(app), "companion-stop").start();
        finish();
    }

    private volatile boolean abandoned;

    @Override boolean bootAbandoned() {
        return abandoned;
    }

    private boolean minimize() {
        String label = getString(R.string.companion_crown);
        PendingIntent press = PendingIntent.getBroadcast(this, 0, new Intent(this, Crown.class),
                PendingIntent.FLAG_IMMUTABLE);
        RemoteAction crown = new RemoteAction(Icon.createWithResource(this, R.drawable.nav_watch), label, label, press);
        PictureInPictureParams params = new PictureInPictureParams.Builder()
                .setAspectRatio(new Rational(4, 5))
                .setActions(java.util.Collections.singletonList(crown))
                .build();
        try {
            if (enterPictureInPictureMode(params)) return true;
        } catch (IllegalArgumentException | IllegalStateException | SecurityException e) {
            android.util.Log.w("iDroid", "Watch PiP unavailable", e);
        }
        android.widget.Toast.makeText(this, R.string.companion_pip_failed, android.widget.Toast.LENGTH_LONG).show();
        return false;
    }

    @Override public void onPictureInPictureModeChanged(boolean small, android.content.res.Configuration config) {
        super.onPictureInPictureModeChanged(small, config);
        if (controls != null) controls.setVisibility(small ? View.GONE : View.VISIBLE);
    }

    LinearLayout withControls(FrameLayout watch, PerformanceOverlay performance) {
        MainActivity a = this;
        // Measure the controls first, even in split screen or with large text.
        // PanelView and WatchCase share exactly the same remaining rectangle.
        LinearLayout parent = new LinearLayout(a);
        parent.setOrientation(LinearLayout.VERTICAL);
        parent.setBackgroundColor(Color.BLACK);
        LinearLayout bar = controls = new LinearLayout(a);
        bar.setVisibility(isInPictureInPictureMode() ? View.GONE : View.VISIBLE);
        Button back = control(a, R.string.companion_return, R.drawable.ic_tray_back);
        back.setOnClickListener(v -> {
            a.startActivity(new Intent(a, MainActivity.class)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP));
            a.finish();
        });
        bar.addView(back, new LinearLayout.LayoutParams(-2, -2, 1));
        if (hasPip(a)) {
            Button pip = control(a, R.string.companion_pip, R.drawable.nav_watch_pip);
            pip.setOnClickListener(v -> minimize());
            LinearLayout.LayoutParams middle = new LinearLayout.LayoutParams(-2, -2, 1);
            middle.setMarginStart(Math.round(8 * getResources().getDisplayMetrics().density));
            bar.addView(pip, middle);
        }
        Button remote = control(a, R.string.companion_remote, R.drawable.nav_remote);
        remote.setOnClickListener(v -> CompanionRemote.show(a, Device.PHONE));
        LinearLayout.LayoutParams right = new LinearLayout.LayoutParams(-2, -2, 1);
        right.setMarginStart(Math.round(8 * a.getResources().getDisplayMetrics().density));
        bar.addView(remote, right);
        int gap = right.getMarginStart();
        bar.setPadding(gap, gap, gap, gap);
        bar.setOnApplyWindowInsetsListener((view, insets) -> {
            int top = insets.getStableInsetTop();
            if (android.os.Build.VERSION.SDK_INT >= 28 && insets.getDisplayCutout() != null)
                top = Math.max(top, insets.getDisplayCutout().getSafeInsetTop());
            view.setPadding(gap, top + gap, gap, gap);
            return insets;
        });
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, -2);
        lp.gravity = Gravity.CENTER_HORIZONTAL;
        parent.addView(bar, lp);
        LinearLayout.LayoutParams stats = new LinearLayout.LayoutParams(-2, -2);
        stats.gravity = Gravity.CENTER_HORIZONTAL;
        parent.addView(performance, stats);
        parent.addView(watch, new LinearLayout.LayoutParams(-1, 0, 1));
        return parent;
    }
}
