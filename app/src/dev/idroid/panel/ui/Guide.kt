// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicText
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp

/** Something a page of a guide offers to do. [quiet]: glass and not blue, for what only stops something. */
class GuideAction(
    val label: String, val enabled: Boolean = true, val quiet: Boolean = false, val onClick: () -> Unit,
)

/**
 * One page of a guide: a picture, what it is about, the cards, and at the bottom the one thing to
 * do next, always in the same place, with a [note] on it above. The [other] way, which is there but
 * not advised, is the last word of what scrolls. Pages of one [step] follow each other in place; a
 * page of a later step comes in from the end of the line.
 */
class GuidePage(
    val step: Int,
    val title: String,
    val body: CharSequence? = null,
    val sections: List<Section> = emptyList(),
    val action: GuideAction? = null,
    val other: GuideAction? = null,
    val note: String? = null,
    /** The [note] is a warning. */
    val warns: Boolean = false,
    /** Where back leads; null: out of the guide, and there is no button for it. */
    val onBack: (() -> Unit)? = null,
    val picture: @Composable ColumnScope.() -> Unit,
)

@Composable
fun Guide(page: GuidePage, back: String, overlay: Overlay) {
    val insets = WindowInsets.safeDrawing.asPaddingValues()
    val top = insets.calculateTopPadding()
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    var foot by remember { mutableIntStateOf(0) }
    // Before the screen's own, which closes an alert first.
    BackHandler(page.onBack != null) { page.onBack?.invoke() }
    Screen(overlay, behind = {
        AnimatedContent(
            page, Modifier.fillMaxSize(),
            transitionSpec = {
                val way = if (targetState.step > initialState.step != rtl) 1 else -1
                (slideInHorizontally(tween(320)) { way * it / 3 } + fadeIn(tween(220, 60))) togetherWith
                    (slideOutHorizontally(tween(320)) { -way * it / 3 } + fadeOut(tween(160)))
            },
            contentKey = { it.step },
        ) { shown ->
            val first = shown.step == 0  // no way back, so no button at the top
            Box(Modifier.fillMaxSize()) {
                Column(
                    Modifier.fillMaxSize().verticalScroll(rememberScrollState())
                        .padding(
                            top = top + if (first) 24.dp else BAR,
                            bottom = 24.dp + with(LocalDensity.current) { foot.toDp() },
                        ),
                    horizontalAlignment = Alignment.CenterHorizontally,
                ) {
                    shown.picture(this)
                    Column(Modifier.sides().column(), verticalArrangement = Arrangement.spacedBy(22.dp)) {
                        Column(
                            Modifier.padding(horizontal = 12.dp).fillMaxWidth(),
                            verticalArrangement = Arrangement.spacedBy(10.dp),
                            horizontalAlignment = Alignment.CenterHorizontally,
                        ) {
                            Text(shown.title, Modifier.semantics { heading() }, Type.title, align = TextAlign.Center)
                            shown.body?.let {
                                RichText(
                                    it, style = Type.callout, color = LocalPalette.current.secondary,
                                    align = TextAlign.Center,
                                )
                            }
                        }
                        shown.sections.forEach { SectionCard(it) }
                        shown.other?.let {
                            Text(
                                it.label,
                                Modifier.align(Alignment.CenterHorizontally).clip(CAPSULE)
                                    .clickable(it.enabled, role = Role.Button, onClick = it.onClick)
                                    .padding(horizontal = 16.dp, vertical = 12.dp),
                                Type.subhead.copy(textDecoration = TextDecoration.Underline),
                                LocalPalette.current.secondary, TextAlign.Center,
                            )
                        }
                    }
                }
                TopFade(if (first) 16.dp else BAR)
            }
        }
        val ground = LocalPalette.current.background
        Box(
            Modifier.align(Alignment.BottomCenter).fillMaxWidth()
                .height(with(LocalDensity.current) { foot.toDp() }).background(
                    Brush.verticalGradient(
                        listOf(ground.copy(alpha = 0f), ground),
                        endY = with(LocalDensity.current) { FOOT_FADE.toPx() },
                    ),
                ),
        )
    }) {
        page.onBack?.let {
            Box(Modifier.padding(top = top + 4.dp).sides()) { GlassButton(Signs.Back, back, onClick = it) }
        }
        Foot(page, Modifier.align(Alignment.BottomCenter).onSizeChanged { foot = it.height })
    }
}

/** The bottom of a page, which does not move with the rest: what scrolls fades out behind it. */
@Composable
private fun Foot(page: GuidePage, modifier: Modifier) {
    val palette = LocalPalette.current
    val below = WindowInsets.safeDrawing.asPaddingValues().calculateBottomPadding()
    Column(
        modifier.padding(top = FOOT_FADE, bottom = below + 14.dp).sides().column(),
        verticalArrangement = Arrangement.spacedBy(10.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        page.note?.let {
            Text(
                it, style = Type.footnote, color = if (page.warns) palette.warn else palette.secondary,
                align = TextAlign.Center,
            )
        }
        page.action?.let {
            val wide = Modifier.fillMaxWidth().heightIn(min = 54.dp)
            if (it.quiet) Box(
                Modifier.glass(CAPSULE).clickable(it.enabled, role = Role.Button, onClick = it.onClick)
                    .then(wide).padding(horizontal = 20.dp, vertical = 8.dp),
                Alignment.Center,
            ) { Text(it.label, style = Type.button, align = TextAlign.Center) }
            else CapsuleButton(it.label, wide, enabled = it.enabled, onClick = it.onClick)
        }
    }
}

private val CAPSULE = RoundedCornerShape(27.dp)
private val FOOT_FADE = 26.dp

/** A step of something long. [detail]: how it goes or what to do, below its title. */
class Stage(val title: String, val at: At, val detail: (@Composable () -> Unit)? = null) {
    enum class At { DONE, NOW, LATER }
}

@Composable
fun Stages(stages: List<Stage>) = Column(
    Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 14.dp),
    verticalArrangement = Arrangement.spacedBy(16.dp),
) {
    val palette = LocalPalette.current
    for (s in stages) Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        when (s.at) {
            Stage.At.DONE -> Sign(Signs.Check, 22.dp, palette.ok)
            Stage.At.NOW -> Box(
                Modifier.size(22.dp).background(Palette.Action.copy(alpha = .22f), CircleShape), Alignment.Center,
            ) {
                Box(Modifier.size(10.dp).background(Palette.Action, CircleShape))
            }
            Stage.At.LATER -> Box(Modifier.size(22.dp).border(2.dp, palette.fill, CircleShape))
        }
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Text(
                s.title, style = if (s.at == Stage.At.NOW) Type.button else Type.callout,
                color = if (s.at == Stage.At.LATER) palette.secondary else palette.ink,
            )
            s.detail?.invoke()
        }
    }
}

/** A quiet panel within a card: a picture of what is to be found elsewhere, or a command to copy. */
@Composable
fun Inset(content: @Composable () -> Unit) = Box(
    Modifier.fillMaxWidth().background(LocalPalette.current.fill.copy(alpha = .1f), RoundedCornerShape(16.dp))
        .padding(horizontal = 14.dp, vertical = 12.dp),
) { content() }

/** What is typed on a computer, a command a line; it can be selected. */
@Composable
fun Code(text: String) = Inset {
    SelectionContainer {
        val style = Type.footnote.merge(color = LocalPalette.current.ink, fontFamily = FontFamily.Monospace)
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            text.lines().forEach { BasicText(it, style = style) }
        }
    }
}

/** The tile a page of a guide begins with. */
@Composable
fun ColumnScope.HeroTile(sign: Signs, color: Color) {
    Box(Modifier.padding(top = 14.dp, bottom = 18.dp)) { IconTile(Tile(sign, color), 62.dp) }
}
