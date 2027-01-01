// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.focusable
import androidx.compose.foundation.gestures.Orientation
import androidx.compose.foundation.gestures.draggable
import androidx.compose.foundation.gestures.rememberDraggableState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.wrapContentHeight
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.rotate
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.key.key
import androidx.compose.ui.input.key.onKeyEvent
import androidx.compose.ui.input.key.type
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.ProgressBarRangeInfo
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.progressBarRangeInfo
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.setProgress
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp

/** A round button of glass with a sign on it, called [label] where it is read out. */
@Composable
fun GlassButton(sign: Signs, label: String, modifier: Modifier = Modifier, onClick: () -> Unit) = Box(
    modifier.size(44.dp).glass(CircleShape).clickable(role = Role.Button, onClick = onClick)
        .semantics { contentDescription = label },
    Alignment.Center,
) { Sign(sign, 21.dp, LocalPalette.current.ink) }

@Composable
fun CapsuleButton(
    label: String,
    modifier: Modifier = Modifier,
    fill: Color = Palette.Action,
    ink: Color = Color.White,
    enabled: Boolean = true,
    onClick: () -> Unit,
) = Box(
    modifier.alpha(if (enabled) 1f else .45f).heightIn(min = 48.dp).clip(RoundedCornerShape(24.dp)).background(fill)
        .clickable(enabled, role = Role.Button, onClick = onClick).padding(horizontal = 20.dp, vertical = 8.dp),
    Alignment.Center,
) { Text(label, style = Type.button, color = ink, align = TextAlign.Center) }

/** Something is going on that has no measure: eight strokes whose light goes around. */
@Composable
fun Spinner(size: Dp, color: Color, modifier: Modifier = Modifier) {
    val turn by rememberInfiniteTransition(label = "spinner")
        .animateFloat(0f, 8f, infiniteRepeatable(tween(900, easing = LinearEasing)), label = "turn")
    Spacer(
        modifier.size(size).semantics { progressBarRangeInfo = ProgressBarRangeInfo.Indeterminate }.drawBehind {
            val r = this.size.minDimension / 2
            for (i in 0..7) rotate(i * 45f) {
                val age = (turn.toInt() - i + 8) % 8
                drawLine(
                    color.copy(alpha = color.alpha * (1f - age * .11f)), Offset(center.x, center.y - r * .5f),
                    Offset(center.x, center.y - r * .9f), r * .18f, StrokeCap.Round,
                )
            }
        },
    )
}

/** How much of something long is done, between 0 and 1, around [content]. */
@Composable
fun Ring(done: Float, content: @Composable ColumnScope.() -> Unit) {
    val track = LocalPalette.current.fill
    val shown by animateFloatAsState(done, tween(500, easing = LinearEasing), label = "ring")
    Box(
        Modifier.size(212.dp).semantics { progressBarRangeInfo = ProgressBarRangeInfo(done, 0f..1f) }.drawBehind {
            val line = 14.dp.toPx()
            val at = Offset(line / 2, line / 2)
            val around = Size(size.width - line, size.height - line)
            drawArc(track, 0f, 360f, false, at, around, style = Stroke(line))
            if (shown > 0f) drawArc(
                Palette.Action, -90f, 360f * shown, false, at, around, style = Stroke(line, cap = StrokeCap.Round),
            )
        },
        Alignment.Center,
    ) { Column(horizontalAlignment = Alignment.CenterHorizontally, content = content) }
}

/** The bar of glass at a page's bottom: what waits, and the one button that settles it. */
@Composable
fun ActionBar(title: String, detail: String, action: String, onAction: () -> Unit) = Row(
    Modifier.fillMaxWidth().glass(RoundedCornerShape(32.dp))
        .padding(start = 20.dp, top = 8.dp, end = 8.dp, bottom = 8.dp),
    horizontalArrangement = Arrangement.spacedBy(12.dp),
    verticalAlignment = Alignment.CenterVertically,
) {
    Column(Modifier.weight(1f)) {
        Text(title, style = Type.section)
        Text(detail, style = Type.footnote)
    }
    CapsuleButton(action, onClick = onAction)
}

/** Where to type what is looked for: a capsule of glass, for a page's bottom, that the keyboard carries up. */
@Composable
fun SearchField(query: String, hint: String, clear: String, onQuery: (String) -> Unit) {
    val palette = LocalPalette.current
    val focus = LocalFocusManager.current
    Row(
        Modifier.fillMaxWidth().glass(RoundedCornerShape(26.dp)).padding(start = 18.dp, end = 4.dp),
        horizontalArrangement = Arrangement.spacedBy(10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Sign(Signs.Search, 20.dp, palette.secondary)
        BasicTextField(
            query, onQuery,
            Modifier.weight(1f).heightIn(min = 52.dp).wrapContentHeight()
                .semantics { contentDescription = hint },
            textStyle = Type.body.merge(fontFamily = LocalFonts.current.of(null), color = palette.ink),
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Search),
            keyboardActions = KeyboardActions { focus.clearFocus() },
            singleLine = true,
            cursorBrush = SolidColor(palette.tint),
        ) { field ->
            Box(contentAlignment = Alignment.CenterStart) {
                if (query.isEmpty()) Text(hint, Modifier.clearAndSetSemantics { }, color = palette.secondary, maxLines = 1)
                field()
            }
        }
        if (query.isNotEmpty()) Box(
            Modifier.size(44.dp).clip(CircleShape).clickable(role = Role.Button) { onQuery("") }
                .semantics { contentDescription = clear },
            Alignment.Center,
        ) { Sign(Signs.Cross, 18.dp, palette.secondary) }
    }
}

/** The picture of a switch. The row it stands in is what is tapped and read out. */
@Composable
fun Toggle(on: Boolean, enabled: Boolean = true) {
    val off = LocalPalette.current.fill
    val at by animateFloatAsState(if (on) 1f else 0f, spring(.8f, 600f), label = "knob")
    val track by animateColorAsState(if (on) Palette.On else off, label = "track")
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    Box(
        Modifier.size(58.dp, 28.dp).drawBehind {
            drawCapsule(track.copy(alpha = track.alpha * if (enabled) 1f else .45f), Offset.Zero, size)
            val gap = 2.dp.toPx()
            val knob = Size(36.dp.toPx(), size.height - 2 * gap)
            val run = size.width - knob.width - 2 * gap
            drawKnob(Offset(gap + run * if (rtl) 1 - at else at, gap), knob)
        },
    )
}

/** A value between 0 and 1, called [label] where it is read out. */
@Composable
fun Slider(label: String, value: Float, enabled: Boolean, modifier: Modifier = Modifier, onChange: (Float) -> Unit) {
    val palette = LocalPalette.current
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    val latest by rememberUpdatedState(value)
    val change by rememberUpdatedState(onChange)
    var width by remember { mutableFloatStateOf(1f) }
    var held by remember { mutableFloatStateOf(0f) }
    val drag = rememberDraggableState { pixels ->
        held += (if (rtl) -pixels else pixels) / width
        change(held.coerceIn(0f, 1f))
    }
    Box(
        modifier.fillMaxWidth().height(44.dp)
            .semantics {
                contentDescription = label
                progressBarRangeInfo = ProgressBarRangeInfo(value, 0f..1f)
                if (enabled) setProgress { change(it.coerceIn(0f, 1f)); true } else disabled()
            }
            .onKeyEvent { key ->
                val step = when (key.key) {
                    Key.DirectionLeft -> if (rtl) .05f else -.05f
                    Key.DirectionRight -> if (rtl) -.05f else .05f
                    else -> return@onKeyEvent false
                }
                if (enabled && key.type == KeyEventType.KeyDown) change((latest + step).coerceIn(0f, 1f))
                enabled
            }
            .focusable(enabled)
            .draggable(drag, Orientation.Horizontal, enabled, onDragStarted = { held = latest })
            .onSizeChanged { width = (it.width - 38f * it.height / 44f).coerceAtLeast(1f) }
            .drawBehind {
                val knob = Size(38.dp.toPx(), 24.dp.toPx())
                val line = 6.dp.toPx()
                val y = (size.height - line) / 2
                val x = (size.width - knob.width) * if (rtl) 1 - value else value
                val fade = if (enabled) 1f else .45f
                drawCapsule(palette.fill, Offset(0f, y), Size(size.width, line))
                val filled = x + knob.width / 2
                drawCapsule(
                    Palette.Action.copy(alpha = fade), Offset(if (rtl) filled else 0f, y),
                    Size(if (rtl) size.width - filled else filled, line),
                )
                drawKnob(Offset(x, (size.height - knob.height) / 2), knob)
            },
    )
}

private fun DrawScope.drawCapsule(color: Color, at: Offset, size: Size) =
    drawRoundRect(color, at, size, CornerRadius(size.height / 2))

/** White on either theme, with a shade that lifts it from a white card. */
private fun DrawScope.drawKnob(at: Offset, size: Size) {
    for (i in 3 downTo 1) {
        val grow = i * .7f.dp.toPx()
        drawCapsule(
            Color.Black.copy(alpha = .045f), Offset(at.x - grow, at.y - grow + 1.dp.toPx()),
            Size(size.width + 2 * grow, size.height + 2 * grow),
        )
    }
    drawCapsule(Color.White, at, size)
}
