// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import dev.idroid.panel.ui.Section

/** Bringing apps, texts and files into the system. */
internal class AppsPage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_cat_apps
    override val available get() = device.supportsIpa() || device == Device.MAC

    override fun sections(): List<Section> = if (device == Device.MAC) listOf(
        Section(
            listOf(action(R.string.mac_dmg, "install disk image hfs apfs 安装 应用 解包 提取 磁盘映像") { MacApps.choose(a) }),
            footer = text(R.string.mac_dmg_detail),
        ),
        Section(
            listOf(link(R.string.files_mac_downloads, keywords = "files finder 文件 访达 传输") { MacApps.downloads(a) }),
            footer = text(R.string.mac_downloads_detail),
        ),
    ) else buildList {
        val device = device
        add(Section(listOf(
            action(R.string.ipa_pick, "tipa package 应用 包") { InstallActivity.pick(a) },
            link(R.string.ipa_history, keywords = "安装记录") { Installer.recover(a); InstallHistory.show(a) },
        )))
        if (!device.ios()) return@buildList
        add(Section(
            listOfNotNull(
                link(R.string.share_install, keywords = "helper share extension 助手 分享") { Installer.manageHelper(a, device) },
                link(R.string.clip_title, keywords = "copy paste 复制 粘贴 同步") { GuestClipboard.menu(a) }
                    .takeIf { device == Device.PHONE },
            ),
            footer = text(if (device == Device.PAD) R.string.share_detail_pad else R.string.share_detail),
        ))
        add(Section(
            listOf(link(R.string.folder_title, keywords = "files directory 文件 目录") { AndroidFolder.choose(a, device) }),
            footer = words(R.string.folder_detail),
        ))
    }
}
