// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.Manifest
import android.content.pm.PackageManager
import android.os.Build
import dev.idroid.panel.ui.Mark
import dev.idroid.panel.ui.RowItem
import dev.idroid.panel.ui.Section
import dev.idroid.panel.ui.SwitchItem

/** What of this phone the system may use, and what Android lets iDroid do. */
internal class HardwarePage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_cat_hardware

    /** A permission taken back in Android's settings turns off what it was for, as the switches show it. */
    override fun shown() {
        if (device != Device.PHONE) return
        if (MicLink.optedIn(a) && !MicLink.enabled(a)) MicLink.toggle(a, false)
        if (CellularLink.optedIn(a) && !CellularLink.granted(a)) CellularLink.toggle(a, false)
    }

    override fun sections(): List<Section> = buildList {
        val device = device
        if (device == Device.PHONE) phone()
        if (device.ios()) {
            add(Section(
                listOf(switch(
                    R.string.settings_background_audio, BackgroundService.BACKGROUND_AUDIO,
                    keywords = "music playback media lock screen 后台 听歌 音乐 锁屏",
                ) { BackgroundService.audioSettingsChanged() }),
                footer = words(R.string.settings_background_audio_detail),
            ))
            add(Section(
                listOf(privilege(HostPrivilege.activeTier())), footer = words(R.string.settings_privilege_detail),
            ))
        }
        add(permissions(device))
    }

    private fun MutableList<Section>.phone() {
        add(Section(
            listOfNotNull(
                switch(R.string.settings_camera, CameraLink.ENABLED, unset = true, keywords = "相机 摄像头"),
                if (!panel.getBoolean(CameraLink.HAS_WIDE, false)) null
                else switch(R.string.camera_wide, CameraLink.PREFER_WIDE, keywords = "wide angle lens 广角 镜头"),
            ),
            footer = text(R.string.settings_camera_detail),
        ))
        add(Section(listOf(
            SwitchItem(text(R.string.mic_input), MicLink.enabled(a), "audio 录音 语音") {
                MicLink.toggle(a, it)
                a.changed()
            },
        )))
        add(Section(
            listOf(switch(
                R.string.settings_audio_effects, MainActivity.AUDIO_EFFECTS, keywords = "sound dolby equalizer 音效 均衡器",
            ) { BackgroundService.audioSettingsChanged() }),
            footer = text(R.string.settings_audio_effects_detail),
        ))
        if (CellularLink.supported(a)) add(Section(
            listOf(SwitchItem(
                text(R.string.cellular_status), CellularLink.optedIn(a) && CellularLink.granted(a),
                "cellular sim carrier phone 蜂窝 双卡 运营商",
            ) { CellularLink.toggle(a, it); a.changed() }),
            footer = text(R.string.cellular_status_detail),
        ))
    }

    private fun permissions(device: Device) = Section(buildList {
        fun state(allowed: Boolean) = text(if (allowed) R.string.permission_allowed else R.string.permission_denied)
        if (device.ios() || device == Device.MAC) add(link(
            R.string.location_access, state(LocationLink.granted(a)), "gps 位置 权限", a::openPermissions,
        ))
        if (Build.VERSION.SDK_INT >= 37) add(link(R.string.net_lan, state(lan()), "lan 局域网 权限", ::askLan))
        val free = Setup.batteryUnrestricted(a)
        add(RowItem(
            text(R.string.battery_item), if (free) null else words(R.string.battery_on),
            mark = if (free) Mark.NEXT else Mark.WARNING, value = if (free) text(R.string.battery_off) else null,
            keywords = "background unrestricted whitelist doze kill 后台 白名单 无限制 杀后台",
        ) { Setup.requestBatteryUnrestricted(a) })
    })

    private fun lan() = a.checkSelfPermission(LAN) == PackageManager.PERMISSION_GRANTED

    private fun askLan() {
        if (!lan() && (a.shouldShowRequestPermissionRationale(LAN) || !panel.getBoolean(LAN_ASKED, false)))
            a.requestPermissions(arrayOf(LAN), REQUEST_LAN)
        else a.openPermissions()
    }

    override fun answered(request: Int, permission: String, granted: Boolean) = when (request) {
        REQUEST_LAN -> panel.edit().putBoolean(LAN_ASKED, true).apply()
        MicLink.REQUEST -> {
            MicLink.toggle(a, granted)
            if (!granted) denied(permission, R.string.mic_input, R.string.mic_denied)
            Unit
        }
        CellularLink.REQUEST ->
            if (CellularLink.granted(a)) CellularLink.toggle(a, true)
            else denied(permission, R.string.cellular_status, R.string.cellular_status_denied)
        else -> Unit
    }

    private companion object {
        const val LAN = Manifest.permission.ACCESS_LOCAL_NETWORK
        const val LAN_ASKED = "lanAsked"
        const val REQUEST_LAN = 37
    }
}
