// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.calculateEndPadding
import androidx.compose.foundation.layout.calculateStartPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.kyant.backdrop.backdrops.layerBackdrop
import com.kyant.backdrop.backdrops.rememberLayerBackdrop

val LocalOverlay = staticCompositionLocalOf<Overlay> { error("no Screen") }

/** A list stretched over a tablet reads worse than one with margins. */
private val COLUMN = 600.dp
internal val BAR = 62.dp

internal fun Modifier.column() = widthIn(max = COLUMN).fillMaxWidth()

/**
 * What every screen is made of: [behind], which the glass shows, what floats [over] it, and over
 * both what an [Overlay] shows.
 */
@Composable
internal fun Screen(
    overlay: Overlay = remember { Overlay() }, behind: @Composable BoxScope.() -> Unit,
    over: @Composable BoxScope.() -> Unit,
) {
    val palette = LocalPalette.current
    val backdrop = rememberLayerBackdrop()
    CompositionLocalProvider(LocalBackdrop provides backdrop, LocalOverlay provides overlay) {
        Box(Modifier.fillMaxSize().background(palette.background)) {
            Box(
                Modifier.fillMaxSize()
                    .then(if (overlay.open) Modifier.clearAndSetSemantics { } else Modifier),
            ) {
                Box(
                    Modifier.fillMaxSize().layerBackdrop(backdrop).background(palette.background),
                    content = behind,
                )
                over()
            }
            OverlayHost(overlay)
        }
    }
    BackHandler(overlay.open) { overlay.dismiss() }
}

/** The margins a column keeps from the sides of the screen. */
@Composable
internal fun Modifier.sides(): Modifier {
    val insets = WindowInsets.safeDrawing.asPaddingValues()
    val direction = LocalLayoutDirection.current
    return padding(
        start = insets.calculateStartPadding(direction) + 16.dp,
        end = insets.calculateEndPadding(direction) + 16.dp,
    )
}

/** What scrolls fades out under the status bar and the [bar] of buttons below it. */
@Composable
internal fun TopFade(bar: Dp = BAR) {
    val ground = LocalPalette.current.background
    val top = WindowInsets.safeDrawing.asPaddingValues().calculateTopPadding()
    Box(
        Modifier.fillMaxWidth().height(top + bar).background(
            Brush.verticalGradient(0f to ground, .8f to ground.copy(alpha = .96f), 1f to ground.copy(alpha = 0f)),
        ),
    )
}

/**
 * One screen of settings: a column that scrolls under a glass back button and the title, and a
 * glass [bar] at the bottom while there is one. The first one, which has no [onBack], begins with
 * the title in large, and has it above once that is scrolled away.
 */
@Composable
fun Page(
    title: String,
    back: String,
    onBack: (() -> Unit)?,
    bar: (@Composable () -> Unit)? = null,
    content: @Composable ColumnScope.() -> Unit,
) {
    var barHeight by remember { mutableIntStateOf(0) }
    val insets = WindowInsets.safeDrawing.asPaddingValues()
    val top = insets.calculateTopPadding()
    val scroll = rememberScrollState()
    val large = onBack == null
    val gone = with(LocalDensity.current) { 52.dp.roundToPx() }
    val above by remember(large) { derivedStateOf { !large || scroll.value > gone } }
    Screen(behind = {
        Column(
            Modifier.fillMaxSize().verticalScroll(scroll).sides()
                .padding(
                    top = top + if (large) 20.dp else BAR,
                    bottom = insets.calculateBottomPadding() + 32.dp + if (bar == null) 0.dp
                        else with(LocalDensity.current) { barHeight.toDp() },
                ),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Column(Modifier.column(), verticalArrangement = Arrangement.spacedBy(22.dp)) {
                if (large) Text(title, Modifier.padding(horizontal = 16.dp).semantics { heading() }, Type.largeTitle)
                content()
            }
        }
        if (above) TopFade()
    }) {
        if (above) Box(Modifier.padding(top = top).sides().fillMaxWidth().height(52.dp)) {
            onBack?.let { GlassButton(Signs.Back, back, Modifier.align(Alignment.CenterStart), it) }
            Text(
                title,
                Modifier.align(Alignment.Center).padding(horizontal = 56.dp)
                    .then(if (large) Modifier.clearAndSetSemantics { } else Modifier.semantics { heading() }),
                Type.headline, align = TextAlign.Center, maxLines = 1, shrink = true,
            )
        }
        AnimatedVisibility(
            bar != null,
            Modifier.align(Alignment.BottomCenter).onSizeChanged { barHeight = it.height }.sides()
                .padding(bottom = insets.calculateBottomPadding() + 12.dp).column(),
            enter = slideInVertically { it * 2 } + fadeIn(),
            exit = slideOutVertically { it * 2 } + fadeOut(),
        ) {
            // Kept while it slides away, when there is none any more.
            val last = remember { arrayOfNulls<@Composable () -> Unit>(1) }
            if (bar != null) last[0] = bar
            last[0]?.invoke()
        }
    }
}
