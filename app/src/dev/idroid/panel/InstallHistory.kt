// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.app.Activity
import android.app.Dialog
import android.text.TextUtils
import android.view.Gravity
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.LinearLayout
import android.widget.ProgressBar
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import dev.idroid.panel.ui.dp
import dev.idroid.panel.ui.label
import dev.idroid.panel.ui.shape
import java.util.concurrent.ScheduledThreadPoolExecutor
import java.util.concurrent.TimeUnit

/** What became of the apps given to the running system to install, and how far those under way are. */
internal class InstallHistory private constructor(private val activity: Activity) {
    private val device = Device.current(activity)
    private val jobs = InstallJobs(device.home(activity))
    private val palette = Dialogs.palette(activity)
    private val rows = column().apply {
        background = shape(palette.fill, dp(20))
        setPadding(dp(16), 0, dp(16), 0)
    }
    private var last: String? = null

    private fun dp(value: Int) = activity.dp(value)

    private fun column() = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }

    private fun LinearLayout.say(text: CharSequence, size: Float, line: Float, color: Color) =
        label(activity, text, size, line, 400, color).also { addView(it, MATCH_PARENT, WRAP_CONTENT) }

    private fun open() {
        val content = column().apply {
            addView(rows, MATCH_PARENT, WRAP_CONTENT)
            say(activity.getString(R.string.ipa_note), 13f, 18f, palette.secondary).setPadding(dp(8), dp(12), dp(8), 0)
        }
        val dialog = Dialogs.sheet(activity).setTitle(R.string.ipa_history).setView(content).create()
        val timer = ScheduledThreadPoolExecutor(1)
        dialog.setOnDismissListener { timer.shutdownNow() }
        content.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) = Unit
            override fun onViewDetachedFromWindow(v: View) {
                timer.shutdownNow()
            }
        })
        dialog.show()
        timer.scheduleWithFixedDelay({
            val all = jobs.list()
            activity.runOnUiThread { if (current(dialog)) render(all) else timer.shutdownNow() }
        }, 0, 450, TimeUnit.MILLISECONDS)
    }

    private fun current(dialog: Dialog) = !activity.isDestroyed && !activity.isFinishing && dialog.isShowing

    private fun render(all: List<InstallJobs.Job>) {
        val state = all.joinToString("\n") { "${it.id} ${it.stage} ${it.bytes} ${it.detail}" }
        if (state == last) return
        last = state
        rows.removeAllViews()
        if (all.isEmpty()) rows.say(activity.getString(R.string.ipa_none), 16f, 22f, palette.ink).setPadding(0, dp(14), 0, dp(14))
        all.forEachIndexed { i, job ->
            if (i > 0) rows.addView(View(activity).apply { setBackgroundColor(palette.separator.toArgb()) }, MATCH_PARENT, 1)
            rows.addView(row(job), MATCH_PARENT, WRAP_CONTENT)
        }
    }

    private fun row(job: InstallJobs.Job) = LinearLayout(activity).apply {
        val running = !job.finished() && job.stage != "recovery"
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(11), 0, dp(11))
        addView(column().apply {
            say(job.name, 16f, 22f, palette.ink).apply {
                maxLines = 2
                ellipsize = TextUtils.TruncateAt.MIDDLE
            }
            say(device.words(activity.getString(stage(job.stage))), 14f, 20f, when {
                running -> palette.secondary
                job.stage == "installed" -> palette.ok
                job.stage in setOf("failed", "invalid", "unpack_failed") -> palette.danger
                else -> palette.warn
            })
            if (job.detail.isNotEmpty() && job.stage != "installed") say(detail(job.detail), 13f, 18f, palette.ink)
            // The job's name begins with when it was made: 20261230-142503-….
            val at = job.id
            var facts = "${at.substring(4, 6)}/${at.substring(6, 8)} ${at.substring(9, 11)}:${at.substring(11, 13)}"
            if (job.bytes > 0) facts += " · " + activity.getString(R.string.ipa_unpacked, Setup.bytes(job.bytes))
            say(facts, 13f, 18f, palette.secondary)
        }, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
        if (running) addView(ProgressBar(activity).apply {
            indeterminateTintList = android.content.res.ColorStateList.valueOf(palette.tint.toArgb())
        }, LinearLayout.LayoutParams(dp(24), dp(24)).apply { marginStart = dp(12) })
    }

    // The daemon's receipt itself stays as it is. A diagnostic that is not known is shown as it is.
    private fun detail(receipt: String): CharSequence {
        val problem = executableProblem(receipt)
        return when {
            problem != 0 -> activity.getString(problem)
            receipt.startsWith("Its Info.plist") -> activity.getString(R.string.ipa_bad_info)
            receipt.startsWith("The IPA file does not have one app") -> activity.getString(R.string.ipa_bad_payload)
            receipt.startsWith("LaunchServices did not") -> device.words(activity.getString(R.string.ipa_register_reason))
            receipt.startsWith("Cannot move") || receipt.startsWith("Cannot preserve") ->
                activity.getString(R.string.ipa_move_reason)
            receipt.startsWith("Installation was interrupted") -> activity.getString(R.string.ipa_interrupted_reason)
            else -> receipt
        }
    }

    companion object {
        @JvmStatic
        fun show(activity: Activity) {
            if (!activity.isFinishing && !activity.isDestroyed) InstallHistory(activity).open()
        }

        @JvmStatic
        fun executableProblem(receipt: String) = when {
            receipt.startsWith("Its executable is missing") || receipt == "Its executable is cut short." ->
                R.string.ipa_bad_executable
            receipt == "It has no 64-bit ARM code." -> R.string.ipa_no_arm64
            receipt == "It is encrypted by the App Store. Only decrypted IPA files can be installed." ->
                R.string.ipa_store_encrypted
            else -> 0
        }

        private fun stage(stage: String) = when (stage) {
            "queued" -> R.string.ipa_queued_job
            "unpacking" -> R.string.ipa_unpacking
            "waiting" -> R.string.ipa_waiting
            "checking" -> R.string.ipa_checking
            "moving" -> R.string.ipa_moving
            "registering" -> R.string.ipa_registering
            "installed" -> R.string.ipa_installed
            "restoring" -> R.string.ipa_restoring
            "restored" -> R.string.ipa_restored
            "recovery" -> R.string.ipa_recovery
            "invalid" -> R.string.ipa_invalid
            "failed" -> R.string.ipa_failed
            "unpack_failed" -> R.string.ipa_unpack_failed
            "interrupted" -> R.string.ipa_interrupted
            "unknown" -> R.string.ipa_no_receipt
            else -> R.string.ipa_result_unknown
        }
    }
}
