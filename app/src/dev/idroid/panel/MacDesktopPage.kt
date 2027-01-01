// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.os.Build
import android.provider.Settings
import android.text.InputType
import android.util.DisplayMetrics
import android.view.Display
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.LinearLayout
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.padding
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import dev.idroid.panel.ui.ChoiceItem
import dev.idroid.panel.ui.Code
import dev.idroid.panel.ui.CustomItem
import dev.idroid.panel.ui.Item
import dev.idroid.panel.ui.Mark
import dev.idroid.panel.ui.NoteItem
import dev.idroid.panel.ui.Option
import dev.idroid.panel.ui.RowItem
import dev.idroid.panel.ui.Section
import dev.idroid.panel.ui.SwitchItem
import kotlin.concurrent.thread

/** What the two pages about macOS on a computer's monitor share. */
internal abstract class MacComputerPage(a: SettingsActivity) : SettingsPage(a) {
    override val available get() = device == Device.MAC

    private var copied by mutableStateOf<String?>(null)

    protected fun save(change: MacDesktop.Config.() -> Unit) {
        MacDesktopPrefs.save(a, MacDesktopPrefs.load(a).apply(change))
        a.changed()
    }

    /** What the computer runs, which the commands to type there depend on. */
    protected fun computer(cfg: MacDesktop.Config): Item {
        val systems = MacDesktop.HostOs.entries
        return ChoiceItem(
            text(R.string.mac_desktop_computer), cfg.hostOs.label, { systems.map { Option(it.label) } }, cfg.hostOs.ordinal,
            keywords = "windows linux 电脑",
        ) { save { hostOs = systems[it] } }
    }

    /** Something to type on the computer, and the ways to get it there. */
    protected fun command(title: Int, command: String): List<Item> = listOf(
        CustomItem(text(title)) { Box(Modifier.padding(horizontal = 12.dp, vertical = 12.dp)) { Code(command) } },
        RowItem(text(if (copied == command) R.string.mac_desktop_copied else R.string.mac_desktop_copy), action = true) {
            a.getSystemService(ClipboardManager::class.java).setPrimaryClip(ClipData.newPlainText("scrcpy", command))
            copied = command
        },
        action(R.string.mac_desktop_share) {
            val send = Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, command)
            a.openAndroid(Intent.createChooser(send, a.getString(R.string.mac_desktop_share_title)))
        },
    )
}

/** macOS on a computer's monitor, or on one at this phone: how to start it there, and how it is drawn. */
internal class MacDesktopPage(a: SettingsActivity) : MacComputerPage(a) {
    override val title = R.string.mac_desktop_title

    private var restarting = false

    override fun sections(): List<Section> {
        val cfg = MacDesktopPrefs.load(a)
        val target = Device.macTargetDisplayMetrics(a)
        val scrcpy = cfg.mode.usesScrcpy()
        val codecs = if (scrcpy) MacDesktopPrefs.availableVideoCodecs() else emptySet()
        return listOf(
            Section(
                listOf(SwitchItem(text(R.string.mac_desktop_enable), cfg.enabled) { save { enabled = it } }),
                footer = text(R.string.mac_desktop_summary_off),
            ),
            launch(cfg, target, codecs),
            picture(cfg, target, codecs),
            input(cfg),
            environment(),
        )
    }

    private fun launch(cfg: MacDesktop.Config, target: IntArray, codecs: Set<MacDesktop.VideoCodec>): Section {
        val start = RowItem(
            text(if (restarting) R.string.mac_desktop_restarting else R.string.mac_desktop_start), action = true,
            mark = if (restarting) Mark.BUSY else null, enabled = !restarting, onClick = ::start,
        )
        if (!cfg.mode.usesScrcpy()) return Section(
            listOf(start), text(R.string.mac_desktop_launch_heading), text(R.string.mac_desktop_launch_external_note),
        )
        val command = MacDesktop.buildCommand(cfg, target[0], target[1], target[2], Build.VERSION.SDK_INT, codecs)
        return Section(
            listOf(link(R.string.mac_desktop_setup_reopen, keywords = "scrcpy adb") { a.open(Pages.MAC_SETUP) }, computer(cfg)) +
                command(R.string.mac_desktop_launch_cmd_label, command) + start,
            text(R.string.mac_desktop_launch_heading),
            text(
                if (cfg.hostOs == MacDesktop.HostOs.MACOS) R.string.mac_desktop_launch_tip_macos
                else R.string.mac_desktop_launch_tip_pc,
            ),
        )
    }

    private fun picture(cfg: MacDesktop.Config, target: IntArray, codecs: Set<MacDesktop.VideoCodec>): Section {
        val scrcpy = cfg.mode.usesScrcpy()
        val presets = MacDesktop.Preset.entries
        val auto = MacDesktop.Config().apply { preset = MacDesktop.Preset.AUTO }
        fun size(preset: MacDesktop.Preset) = when (preset) {
            MacDesktop.Preset.AUTO -> a.getString(
                R.string.mac_desktop_resolution_auto_detail, MacDesktop.resolutionSummary(auto, target[0], target[1], target[2]),
            )
            MacDesktop.Preset.CUSTOM ->
                a.getString(R.string.mac_desktop_resolution_custom_detail, "${cfg.customWidth}×${cfg.customHeight}")
            else -> preset.label
        }
        val modes = MacDesktop.Mode.supportedModesForApi(Build.VERSION.SDK_INT).toList()
        val offered = MacDesktop.VideoCodec.supportedCodecs(codecs).toList()
        val codec = MacDesktop.VideoCodec.resolve(cfg.videoCodec, codecs)
        val rates = MacDesktop.VideoBitRate.entries
        return Section(
            listOfNotNull(
                ChoiceItem(
                    text(R.string.mac_desktop_resolution), size(cfg.preset), { presets.map { Option(size(it)) } },
                    cfg.preset.ordinal, again = cfg.preset == MacDesktop.Preset.CUSTOM, keywords = "size 分辨率 尺寸",
                ) { if (presets[it] == MacDesktop.Preset.CUSTOM) askSize(cfg) else save { preset = presets[it] } },
                ChoiceItem(
                    text(R.string.mac_desktop_mode), text(name(cfg.mode)),
                    { modes.map { Option(text(name(it)), text(detail(it))) } }, modes.indexOf(cfg.mode),
                ) { save { mode = modes[it] } },
                if (!scrcpy) null else ChoiceItem(
                    text(R.string.mac_desktop_video_codec), text(name(codec)),
                    { offered.map { Option(text(name(it)), text(detail(it))) } }, offered.indexOf(codec),
                ) { save { videoCodec = offered[it] } },
                if (!scrcpy) null else ChoiceItem(
                    text(R.string.mac_desktop_video_bitrate), text(name(cfg.videoBitRate)),
                    { rates.map { Option(text(name(it)), text(detail(it))) } }, cfg.videoBitRate.ordinal,
                ) { save { videoBitRate = rates[it] } },
                if (!scrcpy) null
                else SwitchItem(text(R.string.mac_desktop_full_range_color), cfg.fullRangeColor) { save { fullRangeColor = it } },
                if (!scrcpy || !MacDesktop.Mode.supportsAudioForward(Build.VERSION.SDK_INT)) null
                else SwitchItem(text(R.string.mac_desktop_forward_audio), cfg.forwardAudio) { save { forwardAudio = it } },
                if (!cfg.mode.usesMirror()) null
                else SwitchItem(text(R.string.mac_desktop_turn_screen_off), cfg.turnScreenOff) { save { turnScreenOff = it } },
            ),
            text(R.string.mac_desktop_options_heading),
        )
    }

    private fun input(cfg: MacDesktop.Config) = Section(
        listOf(
            SwitchItem(text(R.string.mac_desktop_natural_scroll), cfg.naturalScroll) { save { naturalScroll = it } },
            SwitchItem(text(R.string.mac_desktop_hide_overlay), cfg.hideOverlay) { save { hideOverlay = it } },
            SwitchItem(text(R.string.mac_desktop_swap_alt_cmd), MacDesktopPrefs.swapAltCmd(a), "option command windows") {
                MacDesktopPrefs.setSwapAltCmd(a, it)
                a.changed()
            },
        ),
        footer = text(R.string.mac_desktop_swap_alt_cmd_on),
    )

    /** What of this phone it takes, and where to turn on what is off. */
    private fun environment(): Section {
        val sdk = Build.VERSION.SDK_INT
        val developer = Setup.developerOptions(a)
        val adb = MacDesktopPrefs.isUsbDebuggingEnabled(a)
        val external = ExternalDisplay.pickDisplay(a)
        return Section(
            listOf(
                RowItem(
                    text(R.string.mac_desktop_check_android),
                    a.getString(
                        when {
                            sdk >= 35 -> R.string.mac_desktop_check_android_uhid
                            sdk >= 30 -> R.string.mac_desktop_check_android_mirror
                            MacDesktop.Mode.supportsVirtualDisplay(sdk) -> R.string.mac_desktop_check_android_sdk
                            else -> R.string.mac_desktop_check_android_mirror_sdk
                        },
                        Build.VERSION.RELEASE, sdk,
                    ),
                    mark = if (sdk >= 35) Mark.OK else Mark.WARNING,
                ),
                check(
                    R.string.mac_desktop_check_dev, developer, R.string.mac_desktop_check_dev_off,
                    Settings.ACTION_DEVICE_INFO_SETTINGS,
                ),
                check(
                    R.string.mac_desktop_check_adb, adb, R.string.mac_desktop_check_adb_off,
                    if (developer) Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS else Settings.ACTION_DEVICE_INFO_SETTINGS,
                ),
                RowItem(
                    text(R.string.mac_desktop_check_display),
                    if (external == null) text(R.string.mac_desktop_check_display_none)
                    else a.getString(R.string.mac_desktop_check_display_found, describe(external)),
                    mark = if (external == null) null else Mark.OK,
                ),
            ),
            text(R.string.mac_desktop_status_heading),
        )
    }

    private fun check(title: Int, on: Boolean, off: Int, where: String) =
        if (on) RowItem(text(title), mark = Mark.OK)
        else RowItem(text(title), text(off), mark = Mark.WARNING) { a.openAndroid(Intent(where)) }

    private fun describe(display: Display): String {
        val m = DisplayMetrics()
        @Suppress("DEPRECATION")
        display.getRealMetrics(m)
        val name = display.name?.trim().orEmpty().ifEmpty { a.getString(R.string.mac_external_display) }
        return if (m.widthPixels > 0 && m.heightPixels > 0) "$name (${m.widthPixels}×${m.heightPixels})" else name
    }

    private fun askSize(cfg: MacDesktop.Config) {
        fun field(hint: Int, now: Int) = Dialogs.field(a).apply {
            setHint(hint)
            setText("$now")
            inputType = InputType.TYPE_CLASS_NUMBER
        }
        val width = field(R.string.mac_desktop_custom_width, cfg.customWidth)
        val height = field(R.string.mac_desktop_custom_height, cfg.customHeight)
        val form = LinearLayout(a).apply {
            orientation = LinearLayout.VERTICAL
            addView(width)
            addView(height, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply {
                topMargin = (10 * resources.displayMetrics.density).toInt()
            })
        }
        Dialogs.builder(a).setTitle(R.string.mac_desktop_custom_title).setMessage(R.string.mac_desktop_custom_hint)
            .setView(form).setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton(android.R.string.ok) { _, _ ->
                val w = width.text.toString().trim().toIntOrNull() ?: cfg.customWidth
                val h = height.text.toString().trim().toIntOrNull() ?: cfg.customHeight
                save {
                    preset = MacDesktop.Preset.CUSTOM
                    customWidth = MacDesktop.clampWidth(maxOf(w, h))
                    customHeight = MacDesktop.clampHeight(minOf(w, h))
                }
            }.show()
    }

    /** Opens macOS as it is set here, which takes a restart where it runs in another size. */
    private fun start() {
        save { enabled = true }
        val app = a.applicationContext
        val wanted = Kernel.effectiveMacPanelSpec(app)
        thread(name = "probe-mac") {
            val runs = Kernel.probeRunningMacPanelSpec(app)
            a.runOnUiThread {
                if (a.isFinishing || a.isDestroyed || restarting) return@runOnUiThread
                if (!BootStats.macDesktopRestartNeeded(runs, wanted)) return@runOnUiThread openMac()
                Dialogs.danger(Dialogs.builder(a).setTitle(a.getString(R.string.mac_desktop_restart_title, wanted))
                    .setMessage(
                        if (runs.isNullOrEmpty()) a.getString(R.string.mac_desktop_restart_body_unknown, wanted)
                        else a.getString(R.string.mac_desktop_restart_body, runs),
                    )
                    .setNegativeButton(R.string.mac_desktop_open_without_restart) { _, _ -> openMac() }
                    .setPositiveButton(R.string.mac_desktop_restart_now) { _, _ -> restart() }.show())
            }
        }
    }

    private fun openMac() = a.startActivity(
        Intent(a, MainActivity::class.java).addFlags(
            Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP,
        ),
    )

    private fun restart() {
        if (restarting) return
        restarting = true
        a.changed()
        val app = a.applicationContext
        thread(name = "restart-mac") {
            Kernel.restartMac(app)
            a.runOnUiThread {
                restarting = false
                if (a.isFinishing || a.isDestroyed) return@runOnUiThread
                a.changed()
                // The settings stay: the command to type on the computer is here.
                a.startActivity(
                    Intent(a, MainActivity::class.java).setAction(MainActivity.ACTION_MAC_RESTARTED)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK),
                )
            }
        }
    }

    private fun name(mode: MacDesktop.Mode) = when (mode) {
        MacDesktop.Mode.VIRTUAL_UHID -> R.string.mac_desktop_mode_virtual_uhid
        MacDesktop.Mode.MIRROR_UHID -> R.string.mac_desktop_mode_mirror_uhid
        MacDesktop.Mode.VIRTUAL_SDK -> R.string.mac_desktop_mode_virtual_sdk
        MacDesktop.Mode.MIRROR_SDK -> R.string.mac_desktop_mode_mirror_sdk
        MacDesktop.Mode.EXTERNAL_DISPLAY -> R.string.mac_desktop_mode_external
    }

    private fun detail(mode: MacDesktop.Mode) = when (mode) {
        MacDesktop.Mode.VIRTUAL_UHID -> R.string.mac_desktop_mode_virtual_uhid_desc
        MacDesktop.Mode.MIRROR_UHID -> R.string.mac_desktop_mode_mirror_uhid_desc
        MacDesktop.Mode.VIRTUAL_SDK -> R.string.mac_desktop_mode_virtual_sdk_desc
        MacDesktop.Mode.MIRROR_SDK -> R.string.mac_desktop_mode_mirror_sdk_desc
        MacDesktop.Mode.EXTERNAL_DISPLAY -> R.string.mac_desktop_mode_external_desc
    }

    private fun name(codec: MacDesktop.VideoCodec) = when (codec) {
        MacDesktop.VideoCodec.H265 -> R.string.mac_desktop_video_codec_h265
        MacDesktop.VideoCodec.H264 -> R.string.mac_desktop_video_codec_h264
        MacDesktop.VideoCodec.AV1 -> R.string.mac_desktop_video_codec_av1
    }

    private fun detail(codec: MacDesktop.VideoCodec) = when (codec) {
        MacDesktop.VideoCodec.H265 -> R.string.mac_desktop_video_codec_h265_desc
        MacDesktop.VideoCodec.H264 -> R.string.mac_desktop_video_codec_h264_desc
        MacDesktop.VideoCodec.AV1 -> R.string.mac_desktop_video_codec_av1_desc
    }

    private fun name(rate: MacDesktop.VideoBitRate) = when (rate) {
        MacDesktop.VideoBitRate.M24 -> R.string.mac_desktop_video_bitrate_24
        MacDesktop.VideoBitRate.M40 -> R.string.mac_desktop_video_bitrate_40
        MacDesktop.VideoBitRate.M60 -> R.string.mac_desktop_video_bitrate_60
        MacDesktop.VideoBitRate.M80 -> R.string.mac_desktop_video_bitrate_80
    }

    private fun detail(rate: MacDesktop.VideoBitRate) = when (rate) {
        MacDesktop.VideoBitRate.M24 -> R.string.mac_desktop_video_bitrate_24_desc
        MacDesktop.VideoBitRate.M40 -> R.string.mac_desktop_video_bitrate_40_desc
        MacDesktop.VideoBitRate.M60 -> R.string.mac_desktop_video_bitrate_60_desc
        MacDesktop.VideoBitRate.M80 -> R.string.mac_desktop_video_bitrate_80_desc
    }
}

/** What to install on the computer first. */
internal class MacSetupPage(a: SettingsActivity) : MacComputerPage(a) {
    override val title = R.string.mac_desktop_setup_reopen

    override fun sections(): List<Section> {
        val cfg = MacDesktopPrefs.load(a)
        return listOf(
            Section(listOf(NoteItem(text(R.string.mac_desktop_setup_body)))),
            Section(
                listOf(computer(cfg)) + command(R.string.mac_desktop_setup_install_label, cfg.hostOs.installCommand()),
                text(R.string.mac_desktop_setup_install_label),
                if (cfg.hostOs == MacDesktop.HostOs.LINUX) text(R.string.mac_desktop_setup_linux_note) else null,
            ),
            Section(listOf(link(R.string.mac_desktop_setup_releases) { UpdateCheck.open(a, MacDesktop.SCRCPY_RELEASES_URL) })),
        )
    }
}
