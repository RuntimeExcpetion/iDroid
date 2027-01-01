// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.boundsInWindow
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay

/** One setting. The page that shows it says what it is; this package says what it looks like. */
sealed interface Item {
    /** What it is called, and what the search on the settings' first page finds it by. */
    val title: String
    val icon: Tile? get() = null
    /** Other names for it, for the search alone. */
    val keywords: String get() = ""
}

/** A row's icon: a sign, white on a tile of its own colour ([Hue]). */
class Tile(val sign: Signs, val color: Color)

/** On or off. */
class SwitchItem(
    override val title: String, val on: Boolean, override val keywords: String = "", val onChange: (Boolean) -> Unit,
) : Item

/**
 * One of [options], from a menu that asks for them as it opens, with a [note] on all of them above.
 * One not [enabled] shows its [value] alone. [again]: to choose the one in effect does something too.
 */
class ChoiceItem(
    override val title: String,
    val value: String,
    val options: () -> List<Option>,
    val selected: Int,
    val note: String? = null,
    val enabled: Boolean = true,
    val again: Boolean = false,
    override val icon: Tile? = null,
    override val keywords: String = "",
    val onPick: (Int) -> Unit,
) : Item

/** What stands at the end of a row that is no setting: what became of a check, or where the row leads. */
enum class Mark { OK, WARNING, FAILED, BUSY, NEXT }

/** What can be read, and, where it has an [onClick], tapped. [action]: its title is what is done, not what it is of. */
class RowItem(
    override val title: String,
    val detail: CharSequence? = null,
    override val icon: Tile? = null,
    val mark: Mark? = null,
    val action: Boolean = false,
    val danger: Boolean = false,
    /** Whether it is the one chosen of its section, which a tick shows, or null where nothing is chosen. */
    val selected: Boolean? = null,
    val enabled: Boolean = true,
    /** How it is set now, at the end of the row; a [detail] is what there is to say of it. */
    val value: String? = null,
    override val keywords: String = "",
    val onClick: (() -> Unit)? = null,
) : Item

/** A sentence or two of what is to know, with an [icon] of what it is about or the [mark] of a warning. */
class NoteItem(val text: CharSequence, override val icon: Tile? = null, val mark: Mark? = null) : Item {
    override val title = text.toString()
}

/** What is neither: drawn by the page. [texts]: what can be read in it, for the search. */
class CustomItem(
    override val title: String, override val keywords: String = "", val texts: List<String> = emptyList(),
    val content: @Composable () -> Unit,
) : Item

/**
 * Rows that belong together. The rows have a title and a value only: what does not go without
 * saying is the [footer], in a sentence or two, and a row that needs one of its own is a section.
 */
class Section(val items: List<Item>, val header: String? = null, val footer: String? = null)

private val CARD = RoundedCornerShape(26.dp)

/** A card of rows with its name above and what is to know of them below. [focus]: the title of a row to point out. */
@Composable
fun SectionCard(section: Section, focus: String? = null) = Column(Modifier.fillMaxWidth()) {
    val palette = LocalPalette.current
    section.header?.let {
        Text(
            it, Modifier.padding(start = 16.dp, end = 16.dp, bottom = 8.dp).semantics { heading() },
            Type.section, palette.secondary,
        )
    }
    Column(Modifier.fillMaxWidth().clip(CARD).background(palette.card)) {
        section.items.forEachIndexed { i, item ->
            if (i > 0) Box(
                Modifier.padding(start = if (item.icon == null) 16.dp else 58.dp, end = 16.dp)
                    .fillMaxWidth().height(1.dp).background(palette.separator),
            )
            Pointed(item.title == focus) {
                when (item) {
                    is SwitchItem -> SwitchRow(item)
                    is ChoiceItem -> ChoiceRow(item)
                    is RowItem -> InfoRow(item)
                    is NoteItem -> NoteRow(item)
                    is CustomItem -> item.content()
                }
            }
        }
    }
    section.footer?.let {
        Text(it, Modifier.padding(start = 16.dp, end = 16.dp, top = 8.dp), Type.footnote, palette.secondary)
    }
}

/** Brings a row that was searched for into view and tints it twice. */
@Composable
private fun Pointed(wanted: Boolean, row: @Composable () -> Unit) {
    if (!wanted) return row()
    val request = remember { BringIntoViewRequester() }
    val tint = remember { Animatable(0f) }
    var size by remember { mutableStateOf(IntSize.Zero) }
    val margin = with(LocalDensity.current) { 180.dp.toPx() }
    LaunchedEffect(Unit) {
        delay(250)
        // Clear of the header and of a bar at the bottom.
        request.bringIntoView(Rect(0f, -margin, size.width.toFloat(), size.height + margin))
        repeat(2) {
            tint.animateTo(1f, tween(320))
            tint.animateTo(0f, tween(480))
        }
    }
    Box(
        Modifier.bringIntoViewRequester(request).onSizeChanged { size = it }.drawWithContent {
            drawContent()
            if (tint.value > 0) drawRect(Palette.Action, alpha = .22f * tint.value)
        },
    ) { row() }
}

@Composable
private fun SwitchRow(item: SwitchItem) = Row(
    Modifier.fillMaxWidth().heightIn(min = 52.dp)
        .toggleable(item.on, role = Role.Switch, onValueChange = item.onChange)
        .padding(horizontal = 16.dp, vertical = 10.dp),
    horizontalArrangement = Arrangement.spacedBy(12.dp),
    verticalAlignment = Alignment.CenterVertically,
) {
    Text(item.title, Modifier.weight(1f))
    Toggle(item.on)
}

@Composable
private fun ChoiceRow(item: ChoiceItem) {
    val overlay = LocalOverlay.current
    val palette = LocalPalette.current
    var place by remember { mutableStateOf(Rect.Zero) }
    Row(
        Modifier.fillMaxWidth().heightIn(min = 52.dp)
            .onGloballyPositioned { place = it.boundsInWindow() }
            .clickable(item.enabled, role = Role.DropdownList) {
                overlay.menu(item.title, place, item.options(), item.selected, item.note) {
                    if (item.again || it != item.selected) item.onPick(it)
                }
            }
            .alpha(if (item.enabled) 1f else .5f)
            .padding(horizontal = 16.dp, vertical = 10.dp),
        horizontalArrangement = Arrangement.spacedBy(12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        item.icon?.let { IconTile(it) }
        Named(item.title, palette.ink, item.value, Modifier.weight(1f)) {
            if (item.enabled) Sign(Signs.UpDown, 17.dp, palette.secondary)
        }
    }
}

/** A title with its [value] and [sign] at the end, or below it where the two need more than the row has. */
@Composable
private fun Named(title: String, ink: Color, value: String, modifier: Modifier, sign: @Composable () -> Unit) = FlowRow(
    modifier,
    horizontalArrangement = Arrangement.SpaceBetween,
    verticalArrangement = Arrangement.spacedBy(2.dp, Alignment.CenterVertically),
    itemVerticalAlignment = Alignment.CenterVertically,
) {
    Text(title, Modifier.padding(end = 12.dp), color = ink)
    Row(horizontalArrangement = Arrangement.spacedBy(4.dp), verticalAlignment = Alignment.CenterVertically) {
        Text(value, Modifier.weight(1f, fill = false), color = LocalPalette.current.secondary)
        sign()
    }
}

/** [tile] at the size of a row's, or larger where a page begins with it. */
@Composable
fun IconTile(tile: Tile, size: Dp = 30.dp) = Box(
    Modifier.size(size).background(tile.color, RoundedCornerShape(size * .27f)), Alignment.Center,
) { Sign(tile.sign, size * .64f, Color.White) }

@Composable
private fun InfoRow(item: RowItem) {
    val palette = LocalPalette.current
    val click = item.onClick
    Row(
        Modifier.fillMaxWidth().heightIn(min = 52.dp)
            .then(
                when {
                    click == null -> Modifier.semantics(mergeDescendants = true) { }
                    item.selected != null -> Modifier.selectable(
                        item.selected, item.enabled, Role.RadioButton, onClick = click,
                    )
                    else -> Modifier.clickable(item.enabled, role = Role.Button, onClick = click)
                },
            )
            .alpha(if (item.enabled) 1f else .5f)
            .padding(horizontal = 16.dp, vertical = 8.dp),
        horizontalArrangement = Arrangement.spacedBy(12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        item.icon?.let { IconTile(it) }
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(1.dp)) {
            val ink = if (item.danger) palette.danger else if (item.action) palette.tint else palette.ink
            if (item.value == null) Text(item.title, color = ink) else Named(item.title, ink, item.value, Modifier.fillMaxWidth()) { }
            item.detail?.let {
                RichText(
                    it, style = Type.footnote, color = when (item.mark) {
                        Mark.WARNING -> palette.warn
                        Mark.FAILED -> palette.danger
                        else -> palette.secondary
                    },
                )
            }
        }
        // The tick's place is kept without it: a choice must not break another row's lines.
        item.selected?.let { Box(Modifier.size(21.dp)) { if (it) Sign(Signs.Check, 21.dp, palette.tint) } }
        item.mark?.let { MarkSign(it) }
    }
}

@Composable
private fun NoteRow(item: NoteItem) = Row(
    Modifier.fillMaxWidth().heightIn(min = 52.dp).padding(horizontal = 16.dp, vertical = 11.dp),
    horizontalArrangement = Arrangement.spacedBy(12.dp),
    verticalAlignment = Alignment.CenterVertically,
) {
    item.icon?.let { IconTile(it) }
    RichText(item.text, Modifier.weight(1f), Type.subhead)
    item.mark?.let { MarkSign(it) }
}

@Composable
private fun MarkSign(mark: Mark) {
    val palette = LocalPalette.current
    when (mark) {
        Mark.OK -> Sign(Signs.Check, 21.dp, palette.ok)
        Mark.WARNING -> Sign(Signs.Warning, 21.dp, palette.warn)
        Mark.FAILED -> Sign(Signs.Warning, 21.dp, palette.danger)
        Mark.BUSY -> Spinner(21.dp, palette.secondary)
        Mark.NEXT -> Sign(Signs.Next, 15.dp, palette.secondary)
    }
}
