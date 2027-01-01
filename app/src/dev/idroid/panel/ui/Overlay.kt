// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.TransformOrigin
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.layout.Layout
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.paneTitle
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.constrainHeight
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay

/** One choice of a menu. */
class Option(val label: String, val detail: String? = null)

/**
 * A button of an alert; [danger] for one that ends or deletes something. One that has a [wait] can
 * be pressed after so many seconds, the time the alert takes to read, and says [waiting] until then.
 */
class AlertButton(
    val label: String, val danger: Boolean = false, val wait: Int = 0, val waiting: (Int) -> String = { label },
    val onClick: () -> Unit = {},
)

/** What lies over a [Screen]: one menu or alert at a time, in the same window, whose content its glass shows. */
@Stable
class Overlay {
    internal sealed interface Shown
    internal class Menu(
        val title: String, val anchor: Rect, val options: List<Option>, val selected: Int, val note: String?,
        val onPick: (Int) -> Unit,
    ) : Shown
    internal class Alert(val title: String, val message: CharSequence, val buttons: List<AlertButton>) : Shown

    internal var shown by mutableStateOf<Shown?>(null)
    internal var closing by mutableStateOf(false)
    val open get() = shown != null && !closing

    /** A menu out of the row it belongs to; [anchor] is that row, in the window. [note]: small, above the options. */
    fun menu(
        title: String, anchor: Rect, options: List<Option>, selected: Int, note: String? = null, onPick: (Int) -> Unit,
    ) = show(Menu(title, anchor, options, selected, note, onPick))

    /** Side by side, or one above the other where their words are long; the last is the one asked for. */
    fun alert(title: String, message: CharSequence, vararg buttons: AlertButton) =
        show(Alert(title, message, buttons.toList()))

    fun dismiss() {
        closing = true
    }

    /**
     * Closes [what] for the choice made in it. False if it was closing already: it stays on the
     * screen and can be touched until it has faded, and a second touch must do nothing.
     */
    internal fun answer(what: Shown): Boolean {
        if (shown !== what || closing) return false
        dismiss()
        return true
    }

    private fun show(what: Shown) {
        closing = false
        shown = what
    }
}

@Composable
internal fun OverlayHost(overlay: Overlay) {
    val shown = overlay.shown ?: return
    val progress = remember(shown) { Animatable(0f) }
    LaunchedEffect(shown, overlay.closing) {
        if (overlay.closing) {
            progress.animateTo(0f, tween(150))
            overlay.shown = null
            overlay.closing = false
        } else {
            progress.animateTo(1f, spring(.78f, Spring.StiffnessMediumLow * 1.6f))
        }
    }
    val dim = if (shown is Overlay.Alert) .32f else 0f
    Box(
        Modifier.fillMaxSize()
            .graphicsLayer { alpha = progress.value.coerceIn(0f, 1f) }
            .background(Color.Black.copy(alpha = dim))
            .clickable(remember { MutableInteractionSource() }, null, onClick = overlay::dismiss),
    )
    when (shown) {
        is Overlay.Menu -> MenuPanel(overlay, shown) { progress.value }
        is Overlay.Alert -> AlertPanel(overlay, shown) { progress.value }
    }
}

@Composable
private fun MenuPanel(overlay: Overlay, menu: Overlay.Menu, progress: () -> Float) {
    val insets = WindowInsets.safeDrawing
    val end = if (LocalLayoutDirection.current == LayoutDirection.Ltr) 1f else 0f
    Layout({
        Column(
            Modifier
                .popping(RoundedCornerShape(30.dp)) {
                    val p = progress()
                    scaleX = .55f + .45f * p
                    scaleY = scaleX
                    alpha = p.coerceIn(0f, 1f)
                    transformOrigin = TransformOrigin(end, 0f)
                }
                .semantics { paneTitle = menu.title }
                .selectableGroup()
                .verticalScroll(rememberScrollState())
                .padding(vertical = 10.dp),
        ) {
            menu.note?.let {
                Text(
                    it, Modifier.padding(start = 18.dp, end = 18.dp, top = 6.dp, bottom = 6.dp),
                    Type.footnote, LocalPalette.current.secondary,
                )
            }
            menu.options.forEachIndexed { i, option ->
                Row(
                    Modifier.fillMaxWidth().heightIn(min = 46.dp)
                        .selectable(i == menu.selected, enabled = overlay.open, role = Role.RadioButton) {
                            if (overlay.answer(menu)) menu.onPick(i)
                        }
                        .padding(horizontal = 18.dp, vertical = 6.dp),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Box(Modifier.size(18.dp)) {
                        if (i == menu.selected) Sign(Signs.Check, 18.dp, LocalPalette.current.ink)
                    }
                    Column(Modifier.weight(1f)) {
                        Text(option.label)
                        option.detail?.let { Text(it, style = Type.footnote, color = LocalPalette.current.secondary) }
                    }
                }
            }
        }
    }) { measurables, constraints ->
        val edge = 16.dp.roundToPx()
        val top = insets.getTop(this) + edge
        val bottom = constraints.maxHeight - insets.getBottom(this) - edge
        val wide = menu.options.any { it.detail != null }
        val width = (if (wide) 300.dp else 250.dp).roundToPx().coerceAtMost(constraints.maxWidth - 2 * edge)
        val panel = measurables[0].measure(
            constraints.copy(minWidth = width, maxWidth = width, minHeight = 0,
                maxHeight = (bottom - top).coerceAtMost(460.dp.roundToPx())),
        )
        val inset = 6.dp.roundToPx()
        val x = if (layoutDirection == LayoutDirection.Ltr) menu.anchor.right.toInt() - width - inset
        else menu.anchor.left.toInt() + inset
        val y = menu.anchor.top.toInt().coerceAtMost(bottom - panel.height).coerceAtLeast(top)
        layout(constraints.maxWidth, constraints.maxHeight) {
            panel.place(x.coerceIn(edge, (constraints.maxWidth - edge - width).coerceAtLeast(edge)), y)
        }
    }
}

@Composable
private fun AlertPanel(overlay: Overlay, alert: Overlay.Alert, progress: () -> Float) {
    Box(Modifier.fillMaxSize().padding(36.dp), Alignment.Center) {
        Column(
            Modifier.widthIn(max = 340.dp)
                .popping(RoundedCornerShape(34.dp)) {
                    val p = progress()
                    scaleX = 1.12f - .12f * p
                    scaleY = scaleX
                    alpha = p.coerceIn(0f, 1f)
                }
                .semantics { paneTitle = alert.title }
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(18.dp),
        ) {
            Column(
                Modifier.weight(1f, fill = false).verticalScroll(rememberScrollState())
                    .padding(start = 8.dp, end = 8.dp, top = 8.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text(alert.title, Modifier.semantics { heading() }, Type.alertTitle)
                RichText(alert.message, style = Type.subhead)
            }
            // One that counts changes its words, and must not change places with another at the end of it.
            Buttons(besides = alert.buttons.none { it.wait > 0 }) {
                alert.buttons.forEachIndexed { i, b ->
                    val main = i == alert.buttons.lastIndex
                    var left by remember(b) { mutableIntStateOf(b.wait) }
                    LaunchedEffect(b) {
                        while (left > 0) {
                            delay(1000)
                            left--
                        }
                    }
                    CapsuleButton(
                        if (left > 0) b.waiting(left) else b.label,
                        fill = if (b.danger) Palette.DangerAction else if (main) Palette.Action
                            else LocalPalette.current.fill,
                        ink = if (b.danger || main) Color.White else LocalPalette.current.ink,
                        enabled = left == 0,
                    ) {
                        if (overlay.answer(alert)) b.onClick()
                    }
                }
            }
        }
    }
}

/** Buttons of one width: beside each other if [besides], and none of them has words that need more, or below. */
@Composable
private fun Buttons(besides: Boolean, buttons: @Composable () -> Unit) = Layout(buttons) { all, constraints ->
    val gap = 10.dp.roundToPx()
    val slot = (constraints.maxWidth - gap * (all.size - 1)) / all.size
    val beside = besides && all.all { it.maxIntrinsicWidth(constraints.maxHeight) <= slot }
    val width = if (beside) slot else constraints.maxWidth
    val placed = all.map { it.measure(constraints.copy(minWidth = width, maxWidth = width, minHeight = 0)) }
    val height = if (beside) placed.maxOf { it.height } else placed.sumOf { it.height } + gap * (all.size - 1)
    layout(constraints.maxWidth, constraints.constrainHeight(height)) {
        var at = 0
        for (p in if (beside) placed else placed.reversed()) {
            if (beside) p.placeRelative(at, 0) else p.placeRelative(0, at)
            at += gap + if (beside) p.width else p.height
        }
    }
}
