// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.graphics.Typeface
import android.text.InputFilter
import android.text.InputType
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.LinearLayout
import dev.idroid.panel.ui.ChoiceItem
import dev.idroid.panel.ui.Mark
import dev.idroid.panel.ui.Option
import dev.idroid.panel.ui.RowItem
import dev.idroid.panel.ui.Section
import dev.idroid.panel.ui.SwitchItem
import java.io.IOException

/** Which device iDroid is, and what belongs to the system on it. */
internal class DevicePage(a: SettingsActivity) : SettingsPage(a) {
    override val title = R.string.settings_device

    override fun sections(): List<Section> = buildList {
        val now = device
        val all = Device.listed()
        val here = now.installed(a)
        add(Section(all.map { d ->
            RowItem(
                d.name,
                "${d.system} ${d.version} · " + if (d.installed(a)) text(R.string.welcome_installed)
                    else a.getString(R.string.welcome_download, Setup.bytes(d.downloadTotal())),
                icon = d.tile(), selected = d == now, keywords = "switch 切换",
            ) { if (d != now) a.switchTo(d) }
        }))
        if (now == Device.WATCH) add(Section(
            listOf(SwitchItem(
                text(R.string.settings_watch_charger), BatteryLink.watchOnCharger(a), "nightstand 充电 床头",
            ) { BatteryLink.setWatchOnCharger(a, it); a.changed() }),
            footer = text(R.string.settings_watch_charger_on),
        ))
        val packages = PackagesPage(a)
        if (packages.available) add(Section(listOf(
            RowItem(
                text(packages.title), icon = Pages.PACKAGES.icon, mark = Mark.NEXT, value = packages.summary(),
                keywords = PackagesPage.NAMES,
            ) { a.open(Pages.PACKAGES) },
        )))
        val counts = FirmwareConnections.CHOICES
        add(Section(
            listOf(
                RowItem(
                    text(R.string.settings_serial), mark = Mark.NEXT, value = Kernel.effectiveSerial(a),
                    onClick = ::editSerial,
                ),
                ChoiceItem(
                    text(R.string.settings_download_connections), "${FirmwareConnectionChooser.get(a)}",
                    { counts.map { Option(FirmwareConnectionChooser.label(a, it)) } },
                    counts.indexOf(FirmwareConnectionChooser.get(a)), note = text(R.string.firmware_connections_hint),
                    keywords = "parallel 并行",
                ) { panel.edit().putInt(FirmwareConnections.KEY, counts[it]).apply(); a.changed() },
            ),
            header = text(R.string.settings_advanced),
        ))
        if (now == Device.PHONE && here)
            add(Section(listOf(action(R.string.safe_start, "crash boot 启动失败 崩溃", onClick = a::startSafely))))
        if (all.any { it.installed(a) }) add(Section(listOf(action(
            R.string.settings_delete_system, "remove uninstall storage 存储 空间", danger = true, onClick = a::deleteSystem,
        ))))
    }

    /** The serial number the system says it has (Settings, General, About). */
    private fun editSerial() {
        val system = device.system
        val own = Kernel.serial(a)
        val unset = Kernel.defaultSerial(a)
        val gap = (10 * a.resources.displayMetrics.density).toInt()
        val field = Dialogs.field(a).apply {
            isSingleLine = true
            typeface = Typeface.MONOSPACE
            letterSpacing = .06f
            hint = unset
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS or
                InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
            filters = arrayOf(InputFilter.LengthFilter(Kernel.MAX_SERIAL_LENGTH))
            setText(own)
            setSelection(length())
        }
        val random = Dialogs.button(a, R.string.settings_serial_random) {
            field.error = null
            field.setText(Kernel.randomSerial())
            field.setSelection(field.length())
        }
        // Below the field where its words would leave that too little room.
        random.measure(0, 0)
        val beside = random.measuredWidth <= 11 * gap
        val row = LinearLayout(a).apply {
            orientation = if (beside) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
            addView(field, LinearLayout.LayoutParams(if (beside) 0 else MATCH_PARENT, WRAP_CONTENT, if (beside) 1f else 0f))
            addView(random, LinearLayout.LayoutParams(if (beside) WRAP_CONTENT else MATCH_PARENT, WRAP_CONTENT).apply {
                if (beside) marginStart = gap else topMargin = gap
            })
        }
        val dialog = Dialogs.builder(a).setTitle(R.string.settings_serial)
            .setMessage(a.getString(R.string.settings_serial_detail, system, unset)).setView(row)
            .setNegativeButton(android.R.string.cancel, null).setPositiveButton(android.R.string.ok, null).show()
        // Not the dialog's own answer: it stays open for a number that is none.
        dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE)?.setOnClickListener {
            val wanted = field.text.toString().trim()
            if (wanted.isNotEmpty() && !Kernel.isValidSerial(wanted)) {
                field.error = a.getString(R.string.settings_serial_invalid)
                return@setOnClickListener
            }
            try {
                Kernel.setSerial(a, wanted)
            } catch (e: IOException) {
                return@setOnClickListener a.say(a.getString(R.string.settings_serial_failed, e.message))
            }
            dialog.dismiss()
            a.changed()
        }
    }
}
