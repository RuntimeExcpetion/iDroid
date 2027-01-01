// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.text.InputFilter
import android.text.InputType
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import dev.idroid.panel.ui.Mark
import dev.idroid.panel.ui.RowItem
import dev.idroid.panel.ui.Section
import java.io.File
import java.io.IOException
import kotlin.concurrent.thread

/** What there is for a system that does not do as it should: to tell of it, to look into it, to mend it. */
internal class SupportPage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_cat_support

    private val diagnostics = BootDiagnostics()
    private var reading = false

    override fun shown() = diagnostics.resume()
    override fun left() = diagnostics.pause()

    override fun settle() {
        val zip = Logs.take(device) ?: return
        LogShare.share(a, zip)
    }

    override fun sections(): List<Section> = buildList {
        val device = device
        val ios = device.ios()
        val busy = Logs.busy(device)
        val failure = Logs.failure(device)
        add(Section(
            listOf(
                link(R.string.settings_feedback, keywords = "feedback github issue bug 反馈 报告", onClick = ::report),
                RowItem(
                    text(R.string.settings_logs),
                    if (busy) text(R.string.logs_collecting) else failure?.let { a.getString(R.string.logs_failed, it) },
                    mark = if (busy) Mark.BUSY else if (failure != null) Mark.FAILED else Mark.NEXT,
                    keywords = "zip diagnostic kernel export 诊断 导出",
                ) { Logs.collect(a, device) },
                link(R.string.logs_text, keywords = "preview 预览", onClick = ::preview),
            ),
            footer = text(R.string.settings_logs_privacy),
        ))
        add(Section(
            listOfNotNull(
                link(R.string.net_check, keywords = "connectivity dns 联网") { NetworkCheck.show(a, device) }.takeIf { ios },
                link(R.string.diag_title, keywords = "fps stats 帧率 统计") { diagnostics.show(a) },
                link(R.string.exit_title, keywords = "exit report crash 退出 崩溃") { ExitReport.preview(a) },
                link(R.string.crashes_title, keywords = "launchd jetsam 闪退", onClick = ::crashes).takeIf { ios },
            ),
            header = text(R.string.settings_developer_diagnostics),
        ))
        if (!ios) return@buildList
        add(Section(
            listOf(switch(
                R.string.rebuild_icons, IconCache.REBUILD + device.model, keywords = "repair cache placeholder blank 修复 缓存 空白",
            )),
            footer = words(R.string.rebuild_icons_detail),
        ))
        if (device.installed(a)) add(Section(
            listOf(action(
                R.string.repair_perms, "owner keychain trustd sign-in 钥匙串 登录", onClick = a::repairPermissions,
            )),
            footer = words(R.string.repair_perms_detail),
        ))
    }

    /** Shows exactly what goes in the address before leaving the app; without it, for questions and ideas. */
    private fun report() {
        val soc = if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL else Build.HARDWARE
        val phone = "${Build.MANUFACTURER} ${Build.MODEL}, $soc, Android ${Build.VERSION.RELEASE}"
        val version = UpdateCheck.currentVersion(a)
        Dialogs.builder(a).setTitle(R.string.settings_feedback).setItems(
            arrayOf(a.getString(R.string.feedback_prefill), a.getString(R.string.feedback_chooser)),
            arrayOf("$version · $phone", null),
        ) { _, which ->
            val issues = UpdateCheck.SOURCE + "/issues/new"
            // The field ids in bug.yml. A body parameter bypasses the required form.
            UpdateCheck.open(a, if (which != 0) "$issues/choose" else Uri.parse(issues).buildUpon()
                .appendQueryParameter("template", "bug.yml").appendQueryParameter("version", version)
                .appendQueryParameter("device", phone).build().toString())
        }.setNegativeButton(android.R.string.cancel, null).show()
    }

    /** What of the logs fits in a report, to be read and changed before it is shared. */
    private fun preview() {
        if (reading) return
        reading = true
        val app = a.applicationContext
        thread(name = "log-preview") {
            val text = LogShare.excerpt(app)
            a.runOnUiThread {
                reading = false
                if (a.isFinishing || a.isDestroyed) return@runOnUiThread
                val editor = Dialogs.field(a).apply {
                    maxLines = 10
                    textSize = 13f
                    isSaveEnabled = false
                    inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE or
                        InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                    filters = arrayOf(InputFilter.LengthFilter(40000))
                    setText(text)
                }
                Dialogs.builder(a).setTitle(R.string.logs_text).setMessage(R.string.logs_text_detail).setView(editor)
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(R.string.exit_share) { _, _ -> LogShare.shareSummary(a, editor.text.toString()) }
                    .show()
            }
        }
    }

    /** Read only when opened. No archive, saved history or share intent. */
    private fun crashes() {
        val log = File(device.home(a), "ikernel.log")
        val dialog = Dialogs.builder(a).setTitle(R.string.crashes_title).setMessage(R.string.crashes_reading)
            .setPositiveButton(android.R.string.ok, null).show()
        thread(name = "app-crashes") {
            val found = try {
                AppCrashes.read(log)
            } catch (_: IOException) {
                null
            } catch (_: RuntimeException) {
                null
            }
            a.runOnUiThread {
                if (a.isDestroyed || !dialog.isShowing) return@runOnUiThread
                dialog.setMessage(if (found == null) a.getString(R.string.crashes_failed) else buildList {
                    add(a.getString(R.string.crashes_scope, AppCrashes.GROUPS, AppCrashes.LIMIT / 1024))
                    if (found.isEmpty()) add(a.getString(R.string.crashes_empty))
                    for (e in found) add(a.getString(
                        if (e.extension) R.string.crashes_extension else R.string.crashes_app, e.process, e.signal, e.count,
                    ))
                }.joinToString("\n\n"))
            }
        }
    }
}

/**
 * The logs' archive being made, for as long as the process: a page opened later finds it. It is
 * shared once, by the page that is in front then, and only as the device whose logs it has.
 */
private object Logs {
    private var of by mutableStateOf<Device?>(null)
    private var collecting by mutableStateOf(false)
    private var error by mutableStateOf<String?>(null)
    private var made by mutableStateOf<File?>(null)

    fun busy(device: Device) = collecting && of == device
    fun failure(device: Device) = error.takeIf { of == device }
    fun take(device: Device) = made.takeIf { of == device }?.also { made = null }

    fun collect(c: Context, device: Device) {
        if (busy(device)) return
        of = device
        collecting = true
        error = null
        made = null
        val app = c.applicationContext
        thread(name = "logs") {
            val result = runCatching { LogShare.collect(app) }
            Handler(Looper.getMainLooper()).post {
                // Asked for again meanwhile, as another device: that one's are on the way.
                if (of != device) return@post
                collecting = false
                if (Device.current(app) != device) of = null
                else result.onSuccess { made = it }.onFailure { error = it.message.orEmpty() }
            }
        }
    }
}
