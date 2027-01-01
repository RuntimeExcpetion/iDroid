// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import dev.idroid.panel.ui.ChoiceItem
import dev.idroid.panel.ui.Option
import dev.idroid.panel.ui.Section

/** The languages of the app and of the system in it. */
internal class LanguagePage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_language

    override fun sections(): List<Section> = listOf(Section(listOfNotNull(
        language(R.string.settings_language_app, AppLanguage.labels(a), AppLanguage.selected(a)) {
            AppLanguage.save(a, it)
            IosFiles.rootsChanged(a)
            a.recreate()
        },
        if (!device.ios()) null
        else language(R.string.settings_language_guest, AppLanguage.guestLabels(a), AppLanguage.guestSelected(a)) {
            AppLanguage.saveGuest(a, it)
            a.changed()
        },
    )))

    private fun language(title: Int, names: Array<String>, now: Int, onPick: (String) -> Unit) = ChoiceItem(
        text(title), names[now], { names.map { Option(it) } }, now,
        keywords = "language locale 语言 " + names.drop(1).joinToString(" "),
    ) { onPick(AppLanguage.TAGS[it]) }
}
