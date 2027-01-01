// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.DialogInterface;
import android.graphics.Typeface;
import android.text.InputFilter;
import android.text.InputType;
import android.util.Log;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.Toast;
import java.io.File;
import java.io.IOException;

/**
 * The dialogs about the password of the bootstrap's accounts ({@link BootstrapAccounts}): that it
 * is still the default one, and another for it. One dialog at a time; on the main thread.
 */
final class BootstrapPassword {
    private final Activity activity;
    private final File root;
    private Dialogs.Modal showing;
    private boolean dismissed;

    BootstrapPassword(Activity activity, File root) {
        this.activity = activity;
        this.root = root;
    }

    /** Says that the password is the default one. {@code answered} runs once that is accepted, or changed. */
    void warn(Runnable answered) {
        show(Dialogs.builder(activity)
                .setTitle(R.string.bootstrap_password_default_title)
                .setMessage(words(R.string.bootstrap_password_default))
                .setCancelable(false)
                .setNegativeButton(android.R.string.ok, (dialog, which) -> answered.run())
                .setPositiveButton(R.string.bootstrap_password_change, (dialog, which) ->
                        change(answered, () -> warn(answered)))
                .create());
    }

    /** Asks for another password and sets it: {@code changed} runs then, {@code kept} when it is not set. */
    void change(Runnable changed, Runnable kept) {
        LinearLayout content = new LinearLayout(activity);
        content.setOrientation(LinearLayout.VERTICAL);
        EditText password = field(content, R.string.bootstrap_password_new);
        EditText repeat = field(content, R.string.bootstrap_password_repeat);
        Dialogs.Modal dialog = Dialogs.builder(activity)
                .setTitle(R.string.bootstrap_password_title)
                .setMessage(R.string.bootstrap_password_detail)
                .setView(content)
                .setNegativeButton(android.R.string.cancel, (d, which) -> kept.run())
                .setPositiveButton(R.string.bootstrap_password_change, null)
                .setOnCancelListener(d -> kept.run())
                .create();
        // Set again once shown: the builder's own closes the dialog, whatever was typed.
        dialog.setOnShowListener(d -> dialog.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener(v -> {
            String typed = password.getText().toString();
            if (typed.isEmpty()) {
                password.setError(activity.getString(R.string.bootstrap_password_empty));
                password.requestFocus();
            } else if (typed.equals(BootstrapAccounts.DEFAULT_PASSWORD)) {
                password.setError(activity.getString(R.string.bootstrap_password_same));
                password.requestFocus();
            } else if (!typed.equals(repeat.getText().toString())) {
                repeat.setError(activity.getString(R.string.bootstrap_password_mismatch));
                repeat.requestFocus();
            } else {
                dialog.dismiss();
                set(typed, changed, kept);
            }
        }));
        show(dialog);
    }

    private void set(String password, Runnable changed, Runnable kept) {
        new Thread(() -> {
            String message;
            Runnable next = changed;
            try {
                BootstrapAccounts.setPassword(root, password, GuestFiles::copyGuestAttributes);
                message = words(takenUp() ? R.string.bootstrap_password_changed
                        : R.string.bootstrap_password_next_start).toString();
            } catch (IOException e) {
                Log.w("idroid", "bootstrap password", e);
                message = activity.getString(R.string.bootstrap_password_failed, String.valueOf(e.getMessage()));
                next = kept;
            }
            String said = message;
            Runnable then = next;
            activity.runOnUiThread(() -> {
                Toast.makeText(activity.getApplicationContext(), said, Toast.LENGTH_LONG).show();
                if (!dismissed && !activity.isFinishing() && !activity.isDestroyed()) then.run();
            });
        }, "bootstrap-password").start();
    }

    /** Has a running system take the change up; whether it is in effect. Not on the main thread. */
    private boolean takenUp() {
        if (Kernel.running(activity)) {
            try {
                DaemonClient.forRoot(root).refreshAccounts();
            } catch (IOException e) {
                Log.w("idroid", "bootstrap accounts", e);
            }
        }
        return !BootstrapAccounts.pending(root);
    }

    /** The activity is left: neither a dialog nor an answer of this one's comes any more. */
    void dismiss() {
        dismissed = true;
        if (showing != null) showing.dismiss();
        showing = null;
    }

    private void show(Dialogs.Modal dialog) {
        showing = dialog;
        dialog.show();
    }

    private CharSequence words(int text) {
        return Device.current(activity).words(activity.getString(text));
    }

    private EditText field(LinearLayout parent, int hint) {
        EditText field = Dialogs.field(activity);
        field.setSingleLine(true);
        Typeface font = field.getTypeface();
        field.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        field.setTypeface(font);  // the type of a password sets a monospaced one
        // A pasted line break would be part of the password, and not to be seen.
        field.setFilters(new InputFilter[] {(source, start, end, dest, from, to) -> {
            String typed = source.subSequence(start, end).toString(), kept = typed.replaceAll("\\p{Cntrl}", "");
            return kept.equals(typed) ? null : kept;
        }});
        field.setHint(hint);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        if (parent.getChildCount() > 0) params.topMargin = dp(10);
        parent.addView(field, params);
        return field;
    }

    private int dp(int value) {
        return Math.round(value * activity.getResources().getDisplayMetrics().density);
    }
}
