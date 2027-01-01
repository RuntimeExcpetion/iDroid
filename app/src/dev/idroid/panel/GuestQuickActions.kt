// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.animation.ValueAnimator
import android.annotation.SuppressLint
import android.app.Dialog
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.graphics.Canvas
import android.graphics.Paint
import android.os.Build
import android.os.SystemClock
import android.util.TypedValue
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.Button
import android.widget.ImageButton
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Space
import android.widget.Toast
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import dev.idroid.panel.ui.GlassTier
import dev.idroid.panel.ui.Palette
import dev.idroid.panel.ui.dp
import dev.idroid.panel.ui.name
import dev.idroid.panel.ui.pressed
import dev.idroid.panel.ui.shape
import kotlin.concurrent.thread

/** What the running system can be told without its gestures: a panel of buttons over it, and the button that opens it. */
internal class GuestQuickActions(private val activity: MainActivity, private val panel: PanelView) {
    private val prefs = activity.getSharedPreferences("panel", Context.MODE_PRIVATE)
    private val changed = SharedPreferences.OnSharedPreferenceChangeListener { _, key ->
        if (key == QuickButton.ENABLED) updateButton()
    }
    private var floating: QuickButton? = null
    private var active = false
    private var dialog: Dialog? = null
    private var restarting = false

    fun setActive(active: Boolean) {
        this.active = active
        if (active) prefs.registerOnSharedPreferenceChangeListener(changed)
        else {
            prefs.unregisterOnSharedPreferenceChangeListener(changed)
            close()
        }
        updateButton()
    }

    private fun updateButton() {
        val show = active && !restarting && dialog == null && prefs.getBoolean(QuickButton.ENABLED, true)
        if (show && floating == null) {
            floating = QuickButton(activity, prefs, ::show, panel)
                .also { it.attach(activity.findViewById(android.R.id.content)) }
        }
        floating?.visibility = if (show) View.VISIBLE else View.GONE
    }

    private fun close() {
        dialog?.dismiss()
        dialog = null
    }

    fun show() {
        if (restarting || dialog?.isShowing == true) return
        val shown = Board()
        dialog = shown
        shown.setOnDismissListener {
            if (it === dialog) dialog = null
            updateButton()
        }
        shown.show()
        updateButton()
    }

    private fun guest(command: Char) {
        if (!Installer.quickAction(activity, command.code.toByte()))
            Toast.makeText(activity, R.string.nav_unavailable, Toast.LENGTH_SHORT).show()
    }

    private fun restart() {
        if (restarting) return
        restarting = true
        close()
        val app = activity.applicationContext
        thread(name = "restart guest") {
            Kernel.restartPhone(app)
            activity.runOnUiThread { if (!activity.isFinishing && !activity.isDestroyed) activity.recreate() }
        }
    }

    private fun confirmRestart(both: Boolean) {
        Dialogs.danger(
            Dialogs.builder(activity).setMessage(if (both) R.string.companion_restart else R.string.nav_confirm_restart)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(android.R.string.ok) { _, _ -> restart() }.show(),
        )
    }

    /** The panel, which lets the picture behind it through where Android blurs that. */
    private inner class Board : Dialog(activity, R.style.Idroid_Dialog_Transparent) {
        private val palette = Dialogs.palette(activity)

        init {
            setTitle(R.string.nav_title)
            val blurs = Build.VERSION.SDK_INT >= 31 && GlassTier.of(activity) != GlassTier.SOLID &&
                activity.windowManager.isCrossWindowBlurEnabled
            val width = dp((activity.resources.configuration.screenWidthDp - 32).coerceAtMost(344))
            val rows = LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), dp(14), dp(14), dp(14))
            }
            val actions = actions()
            val size = (width / actions.size - dp(12)).coerceAtMost(dp(52))
            rows.addView(LinearLayout(activity).apply {
                for ((i, action) in actions.withIndex()) {
                    if (i > 0) addView(Space(activity), LinearLayout.LayoutParams(0, 0, 1f))
                    addView(action, LinearLayout.LayoutParams(size, size))
                }
            })
            val more = more()
            rows.addView(LinearLayout(activity).apply {
                for (action in more) addView(action, LinearLayout.LayoutParams(0, size, 1f).apply { marginEnd = dp(GAP) })
                addView(HoldToRestart(more, width - 2 * dp(14)), LinearLayout.LayoutParams(0, size, 1f))
            }, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(14) })
            setContentView(ScrollView(activity).apply {
                isVerticalScrollBarEnabled = false
                addView(rows)
            })
            window?.apply {
                setBackgroundDrawable(shape(if (blurs) palette.glass.copy(alpha = .66f) else palette.solidGlass, dp(34))
                    .apply { setStroke(dp(1), palette.separator.toArgb()) })
                if (blurs) setBackgroundBlurRadius(dp(28))
                setLayout(width, WRAP_CONTENT)
                addFlags(android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND)
                setDimAmount(.2f)
            }
        }

        private fun actions() = listOf(
            button(R.drawable.nav_home, R.string.tv_home).to(panel::home),
            button(R.drawable.ic_tray_back, R.string.nav_back).to {
                if (panel.backStart(0f, panel.height / 2f)) panel.backEnd(true)
            },
            button(R.drawable.ic_tray_switcher, R.string.nav_switcher).to(panel::appSwitcher),
            button(R.drawable.nav_control, R.string.nav_control_hint).to { guest('C') }.apply {
                setOnLongClickListener {
                    close()
                    guest('N')
                    true
                }
            },
            activity.isScreenPinned.let { on ->
                button(R.drawable.nav_pin, if (on) R.string.nav_unpin else R.string.nav_pin, on).to(activity::toggleScreenPin)
            },
        )

        /** What leaves the system, beside its restart. */
        private fun more() = buildList {
            if (WatchActivity.available(activity)) {
                add(button(R.drawable.nav_watch, R.string.companion_open).to {
                    activity.unpinIfPinned()
                    activity.startActivity(Intent(activity, WatchActivity::class.java))
                })
                add(button(R.drawable.nav_remote, R.string.companion_remote).to { CompanionRemote.show(activity, Device.WATCH) })
            }
            add(button(R.drawable.nav_settings, R.string.settings_title).to {
                activity.unpinIfPinned()
                activity.startActivity(Intent(activity, SettingsActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            })
        }

        private fun <T : View> T.to(action: () -> Unit) = apply {
            setOnClickListener {
                close()
                action()
            }
        }

        private fun dp(value: Int) = activity.dp(value)

        private fun icon(of: Int, color: Color) = ImageView(activity).apply {
            setImageResource(of)
            setColorFilter(color.toArgb())
            scaleType = ImageView.ScaleType.CENTER
        }

        /** A button with no name on it: it [says] what it is to a finger that rests on it. [on]: what it does is in effect. */
        private fun button(icon: Int, says: Int, on: Boolean = false) = ImageButton(activity).apply {
            setImageResource(icon)
            setColorFilter((if (on) Color.White else palette.ink).toArgb())
            scaleType = ImageView.ScaleType.CENTER
            setPadding(0, 0, 0, 0)
            background = pressed(palette, shape(if (on) Palette.Action else palette.fill, dp(26)))
            contentDescription = activity.getString(says)
            tooltipText = contentDescription
        }

        /**
         * It fills while it is held. Release, leaving it, a second finger or closing the panel cancels that.
         * A touch makes it as wide as the [room] of its row, where those [beside] it were, and only then it
         * has words: that it is to be held. They stay for a moment, to be read after a mere tap.
         */
        @SuppressLint("ClickableViewAccessibility")
        private inner class HoldToRestart(private val beside: List<View>, room: Int) : LinearLayout(activity) {
            private val says = Device.current(activity).words(activity.getString(R.string.nav_restart))
            private val words = name(activity, says, 14f, 18f, 600, palette.danger).apply { isSingleLine = true }
            private val wordsWidth = words.run {
                val most = room - dp(24 + 8 + 2 * 14)
                measure(MeasureSpec.UNSPECIFIED, MeasureSpec.UNSPECIFIED)
                // What to do can be at the end of them: long ones get smaller and are not cut.
                if (measuredWidth > most) setTextSize(TypedValue.COMPLEX_UNIT_PX, textSize * most / measuredWidth)
                measuredWidth.coerceAtMost(most)
            }
            private var open = 0f
            private val opening = ValueAnimator().apply {
                duration = 220
                addUpdateListener { open(it.animatedValue as Float) }
            }
            private val shut = Runnable { openTo(0f) }
            private val paint = Paint().apply { color = palette.danger.copy(alpha = .28f).toArgb() }
            private var since = 0L
            private val fire = Runnable {
                if (since == 0L || !isShown) return@Runnable
                cancel()
                performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                if (Kernel.companionRunning(activity)) confirmRestart(true) else restart()
            }

            init {
                gravity = Gravity.CENTER
                contentDescription = says
                tooltipText = says
                background = shape(palette.fill, dp(26))
                clipToOutline = true
                addView(icon(R.drawable.nav_restart, palette.danger), LayoutParams(dp(24), dp(24)))
                addView(words, LayoutParams(0, WRAP_CONTENT))
                // Keyboard and accessibility users confirm in a dialog instead of holding the screen.
                setOnClickListener { confirmRestart(Kernel.companionRunning(activity)) }
            }

            private fun openTo(end: Float) {
                opening.cancel()
                opening.setFloatValues(open, end)
                opening.start()
            }

            private fun open(part: Float) {
                open = part
                for (view in beside) {
                    view.alpha = 1 - part
                    view.updateLayout { weight = 1 - part; marginEnd = Math.round((1 - part) * dp(GAP)) }
                }
                words.alpha = part
                words.updateLayout { width = Math.round(part * wordsWidth); marginStart = Math.round(part * dp(8)) }
            }

            private fun View.updateLayout(change: LayoutParams.() -> Unit) {
                layoutParams = (layoutParams as LayoutParams).apply(change)
            }

            private fun cancel() {
                if (since == 0L) return
                since = 0
                removeCallbacks(fire)
                postDelayed(shut, READ_MS)
                invalidate()
            }

            override fun onDetachedFromWindow() {
                cancel()
                removeCallbacks(shut)
                opening.cancel()
                super.onDetachedFromWindow()
            }

            override fun getAccessibilityClassName(): CharSequence = Button::class.java.name

            override fun onTouchEvent(event: MotionEvent): Boolean {
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        removeCallbacks(shut)
                        openTo(1f)
                        since = SystemClock.uptimeMillis()
                        postDelayed(fire, HOLD_MS)
                        invalidate()
                    }
                    MotionEvent.ACTION_MOVE ->
                        if (event.x < 0 || event.y < 0 || event.x >= width || event.y >= height) cancel()
                    else -> cancel()
                }
                return true
            }

            override fun dispatchDraw(canvas: Canvas) {
                if (since != 0L) {
                    val done = width * ((SystemClock.uptimeMillis() - since).toFloat() / HOLD_MS).coerceAtMost(1f)
                    val start = if (layoutDirection == LAYOUT_DIRECTION_RTL) width - done else 0f
                    canvas.drawRect(start, 0f, start + done, height.toFloat(), paint)
                    postInvalidateOnAnimation()
                }
                super.dispatchDraw(canvas)
            }
        }
    }

    companion object {
        const val ACTION = "dev.idroid.panel.GUEST_QUICK_ACTIONS"
        private const val HOLD_MS = 1500L
        private const val READ_MS = 1500L
        /** Between the buttons of the last row, in dp. */
        private const val GAP = 10
    }
}
