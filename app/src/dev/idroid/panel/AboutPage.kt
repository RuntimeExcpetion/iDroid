// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.content.Context
import android.util.TypedValue
import android.widget.ImageView
import android.widget.TextView
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import dev.idroid.panel.ui.LocalPalette
import dev.idroid.panel.ui.Mark
import dev.idroid.panel.ui.RowItem
import dev.idroid.panel.ui.Section
import dev.idroid.panel.ui.SwitchItem
import dev.idroid.panel.ui.Text
import dev.idroid.panel.ui.Type
import dev.idroid.panel.ui.typeface
import java.io.IOException

/** Which iDroid this is, whether there is a newer one, and where it comes from. */
internal class AboutPage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_cat_about

    override fun settle() = Update.offer(a)

    override fun sections(): List<Section> = listOf(
        Section(listOf(update())),
        Section(
            listOf(SwitchItem(text(R.string.settings_beta), UpdateCheck.beta(a), "test pre release 测试版 预览版") {
                UpdateCheck.setBeta(a, it)
                if (it) Update.check(a) else Update.forget()  // what turning it on is for
                a.changed()
            }),
            footer = text(R.string.settings_beta_note),
        ),
        Section(
            listOf(
                web(R.string.about_site, UpdateCheck.SITE, "website 官网"),
                web(R.string.about_source, UpdateCheck.SOURCE, "github 源码 仓库"),
                web(R.string.about_releases, UpdateCheck.SOURCE + "/releases", "versions download 发布 下载"),
                link(R.string.settings_licenses, keywords = "open source gpl 开源") { a.open(Pages.LICENSES) },
            ),
            footer = text(R.string.about_firmware) + "\n\n" + text(R.string.about_trademark),
        ),
    )

    private fun update(): RowItem {
        val newer = Update.newer
        val error = Update.error
        return RowItem(
            text(R.string.settings_update),
            when {
                Update.checking -> text(R.string.update_checking)
                error != null -> a.getString(R.string.update_failed, error)
                newer != null -> a.getString(R.string.update_available, newer.version)
                Update.checked -> a.getString(R.string.update_latest, UpdateCheck.currentVersion(a))
                else -> null
            },
            mark = when {
                Update.checking -> Mark.BUSY
                error != null -> Mark.FAILED
                Update.checked && newer == null -> Mark.OK
                else -> null
            },
            action = true, keywords = "version upgrade ota 升级 版本",
        ) { Update.check(a) }
    }

    private fun web(title: Int, address: String, keywords: String) =
        link(title, keywords = keywords) { UpdateCheck.open(a, address) }

    @Composable
    override fun Header() = Column(
        Modifier.fillMaxWidth().padding(top = 4.dp), Arrangement.spacedBy(4.dp), Alignment.CenterHorizontally,
    ) {
        // In the shape that the launcher gives it.
        AndroidView({ ImageView(it).apply { setImageDrawable(a.applicationInfo.loadIcon(a.packageManager)) } }, Modifier.size(84.dp))
        Text("iDroid", Modifier.padding(top = 8.dp), Type.title)
        Text(
            a.getString(R.string.settings_version, UpdateCheck.currentVersion(a)), style = Type.subhead,
            color = LocalPalette.current.secondary, align = TextAlign.Center,
        )
    }
}

/** What the latest check for a newer version found, for as long as the process: it may end while no page is open. */
private object Update {
    var checking by mutableStateOf(false)
        private set
    var checked by mutableStateOf(false)
        private set
    var error by mutableStateOf<String?>(null)
        private set
    var newer by mutableStateOf<UpdateCheck.Release?>(null)
        private set
    private var offered = true
    private var turn = 0
    private var beta = false

    fun check(c: Context) {
        val wanted = UpdateCheck.beta(c)
        if (checking && beta == wanted) return
        beta = wanted
        forget()
        val asked = turn
        checking = true
        UpdateCheck.check(c.applicationContext) { found, failure ->
            if (asked != turn) return@check  // other builds are asked for since
            checking = false
            checked = true
            error = failure
            newer = found
            offered = found == null
        }
    }

    fun forget() {
        turn++
        checking = false
        checked = false
        error = null
        newer = null
        offered = true
    }

    /** Once for each check, by the page in front as it ends. */
    fun offer(a: SettingsActivity) {
        val release = newer ?: return
        if (offered) return
        offered = true
        UpdateCheck.offer(a, release, false)
    }
}

/** Under what terms iDroid and what is in it come. */
internal class LicensesPage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_licenses

    override fun sections(): List<Section> = listOf(
        Section(
            listOfNotNull(
                RowItem(text(R.string.licenses_gpl), "GPL-3.0-or-later", mark = Mark.NEXT) { a.open(Pages.LICENSE) },
                link(R.string.licenses_notices) { a.open(Pages.NOTICES) }.takeIf { carried(a, NOTICES) },
            ),
            footer = text(R.string.licenses_body),
        ),
        Section(
            listOf(
                part("reims-vgpu", "GPL-2.0-or-later OR LGPL-3.0-or-later", "github.com/steelbrain/reims-vgpu"),
                part("metal2vulkan", "GPL-2.0-or-later OR LGPL-3.0-or-later", "github.com/steelbrain/metal2vulkan"),
                part("go-apfs", "Apache-2.0", "github.com/blacktop/go-apfs"),
                part("lzfse-cgo (LZFSE)", "MIT, BSD-3-Clause", "github.com/blacktop/lzfse-cgo"),
                part("liblzraven-rs (LZRaven)", "GPL-2.0-or-later", "github.com/GravityLinux/liblzraven-rs"),
                part("go-plist", "BSD", "github.com/blacktop/go-plist"),
                part("golang-lru", "MPL-2.0", "github.com/hashicorp/golang-lru"),
                part("Go", "BSD-3-Clause", "go.dev/LICENSE"),
                part(
                    text(R.string.licenses_robot), "CC BY 3.0",
                    "developer.android.com/distribute/marketing-tools/brand-guidelines",
                ),
            ),
            header = text(R.string.licenses_components),
        ),
    )

    private fun part(name: String, license: String, address: String) =
        RowItem(name, license, mark = Mark.NEXT) { UpdateCheck.open(a, "https://$address") }
}

/** One of the texts that come with the app. */
internal class TextPage(a: SettingsActivity, override val title: Int, private val file: String) : SettingsPage(a) {
    override fun sections(): List<Section> = emptyList()

    @Composable
    override fun Header() {
        val words = remember { asset(a, file)?.let(::reflow) ?: a.getString(R.string.licenses_missing, file) }
        val ink = LocalPalette.current.ink
        // Selected and copied across all of it, which is long: Android's own view does that better.
        AndroidView(
            { c ->
                TextView(c).apply {
                    typeface = typeface(c, 400)
                    setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
                    setLineSpacing(0f, 1.15f)
                    setTextIsSelectable(true)
                    text = words
                }
            },
            Modifier.fillMaxWidth().padding(horizontal = 4.dp),
        ) { it.setTextColor(ink.toArgb()) }
    }

    /**
     * A license file's lines, broken for a terminal's 80 columns, made into paragraphs that the
     * screen breaks: a line goes on the one before it unless it is blank, or indented (a
     * paragraph's or a section's start), or the one before is blank or a part's heading
     * ("== name", scripts/build-apk.sh).
     */
    private fun reflow(text: String) = buildString {
        var before = ""
        for (line in text.lineSequence()) {
            val joins = before.isNotBlank() && line.isNotBlank() && !line[0].isWhitespace() &&
                !line.startsWith("==") && !before.startsWith("==")
            if (isNotEmpty()) append(if (joins) ' ' else '\n')
            append(line.trim())
            before = line
        }
    }
}

internal const val NOTICES = "NOTICES.txt"

private fun carried(c: Context, name: String) = try {
    c.assets.open(name).close()
    true
} catch (_: IOException) {
    false
}

private fun asset(c: Context, name: String): String? = try {
    c.assets.open(name).bufferedReader().use { it.readText() }
} catch (_: IOException) {
    null
}
