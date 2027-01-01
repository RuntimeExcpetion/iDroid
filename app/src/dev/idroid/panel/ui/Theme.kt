// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import android.content.Context
import android.graphics.Typeface
import android.graphics.fonts.FontStyle
import android.os.Build
import android.text.Spanned
import android.text.style.StyleSpan
import androidx.compose.foundation.IndicationNodeFactory
import androidx.compose.foundation.LocalIndication
import androidx.compose.foundation.interaction.InteractionSource
import androidx.compose.foundation.interaction.PressInteraction
import androidx.compose.foundation.text.BasicText
import androidx.compose.foundation.text.TextAutoSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.remember
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.snap
import androidx.compose.animation.core.tween
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.ContentDrawScope
import androidx.compose.ui.node.DelegatableNode
import androidx.compose.ui.node.DrawModifierNode
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.ExperimentalTextApi
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.Font
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontVariation
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.LineHeightStyle
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.sp
import dev.idroid.panel.R
import kotlinx.coroutines.launch

/** The colours of the app's own screens, once for a light and once for a dark one. */
@Immutable
class Palette(
    val dark: Boolean,
    val background: Color,
    val card: Color,
    val ink: Color,
    val secondary: Color,
    val separator: Color,
    /** Text and signs that can be tapped. */
    val tint: Color,
    val danger: Color,
    /** What a check found: as it should be, and worth knowing. */
    val ok: Color,
    val warn: Color,
    /** A track, a quiet button, a row while a finger is on it. */
    val fill: Color,
    /** Laid over what glass shows through it, so that its text can be read. */
    val glass: Color,
    /** Glass where nothing shows through ([GlassTier.SOLID]). */
    val solidGlass: Color,
) {
    companion object {
        val Light = Palette(
            dark = false,
            background = Color(0xFFF2F2F7),
            card = Color(0xFFFFFFFF),
            ink = Color(0xFF0B0B0F),
            secondary = Color(0xFF62626A),
            separator = Color(0x243C3C43),
            tint = Color(0xFF0060D6),
            danger = Color(0xFFC9001A),
            ok = Color(0xFF1E7F38),
            warn = Color(0xFF9A5B00),
            fill = Color(0x24767680),
            glass = Color(0xFFFFFFFF),
            solidGlass = Color(0xFFF9F9FB),
        )
        val Dark = Palette(
            dark = true,
            background = Color(0xFF000000),
            card = Color(0xFF1C1C1F),
            ink = Color(0xFFF5F5F7),
            secondary = Color(0xFFA3A3AB),
            separator = Color(0x1FFFFFFF),
            tint = Color(0xFF62B2FF),
            danger = Color(0xFFFF7A70),
            ok = Color(0xFF4FCB74),
            warn = Color(0xFFFFB547),
            fill = Color(0x52767680),
            glass = Color(0xFF2C2C32),
            solidGlass = Color(0xFF2C2C32),
        )
        /** The one filled button of a screen, and a switch that is on: the same in both. */
        val Action = Color(0xFF0A64DC)
        val DangerAction = Color(0xFFD0021B)
        val On = Color(0xFF30B653)
    }
}

/** The colours of the tiles icons stand on: the same in light and dark. */
object Hue {
    val Blue = Color(0xFF0A64DC)
    val Indigo = Color(0xFF5B52D6)
    val Purple = Color(0xFF7A3FD0)
    val Slate = Color(0xFF4A5568)
    val Orange = Color(0xFFC2410C)
    val Teal = Color(0xFF0F766E)
    val Green = Color(0xFF1E7F38)
    val Grey = Color(0xFF6B7280)
    val Red = Color(0xFFC9001A)
}

val LocalPalette = staticCompositionLocalOf { Palette.Light }

/** Inter for a view that is not Compose; before Android 10 the system's font. See [Fonts]. */
fun typeface(c: Context, weight: Int): Typeface = typefaces.getOrPut(weight) {
    if (Build.VERSION.SDK_INT < 29) {
        return@getOrPut Typeface.create(if (weight < 500) "sans-serif" else "sans-serif-medium", Typeface.NORMAL)
    }
    val font = android.graphics.fonts.Font.Builder(c.resources, R.font.inter)
        .setWeight(weight).setFontVariationSettings("'wght' $weight").build()
    Typeface.CustomFallbackBuilder(android.graphics.fonts.FontFamily.Builder(font).build())
        .setStyle(FontStyle(weight, FontStyle.FONT_SLANT_UPRIGHT)).setSystemFallback("sans-serif").build()
}

private val typefaces = HashMap<Int, Typeface>()

/**
 * Inter for the scripts it has (app/res/font/inter.ttf); the system's fonts have the others. From
 * Android 10 on the typeface says its weight itself: by it the system picks, or makes, a bold for
 * those others too, which Compose asks of the font it was given alone.
 */
internal class Fonts(c: Context) {
    private val regular = family(c, FontWeight.Normal)
    private val semibold = family(c, FontWeight.SemiBold)
    private val bold = family(c, FontWeight.Bold)

    fun of(weight: FontWeight?) = when (weight) {
        FontWeight.SemiBold -> semibold
        FontWeight.Bold -> bold
        else -> regular
    }

    @OptIn(ExperimentalTextApi::class)
    private fun family(c: Context, weight: FontWeight): FontFamily {
        val w = weight.weight
        if (Build.VERSION.SDK_INT < 29) {
            return FontFamily(Font(R.font.inter, weight, variationSettings = FontVariation.Settings(FontVariation.weight(w))))
        }
        return FontFamily(typeface(c, w))
    }

    companion object {
        private var made: Fonts? = null
        fun get(c: Context) = made ?: Fonts(c.applicationContext).also { made = it }
    }
}

internal val LocalFonts = staticCompositionLocalOf<Fonts> { error("no IdroidTheme") }

private fun style(size: Int, line: Int, weight: FontWeight = FontWeight.Normal, spacing: Double = 0.0) = TextStyle(
    fontWeight = weight,
    fontSize = size.sp,
    lineHeight = line.sp,
    letterSpacing = spacing.sp,
    lineHeightStyle = LineHeightStyle(LineHeightStyle.Alignment.Center, LineHeightStyle.Trim.None),
)

/** The sizes text comes in. */
object Type {
    val largeTitle = style(34, 42, FontWeight.Bold, -.6)
    val title = style(29, 36, FontWeight.Bold, -.3)
    val alertTitle = style(18, 25, FontWeight.Bold)
    val headline = style(17, 24, FontWeight.SemiBold)
    val body = style(17, 23)
    val callout = style(16, 22)
    val button = style(16, 22, FontWeight.SemiBold)
    val subhead = style(15, 21)
    val section = style(15, 20, FontWeight.SemiBold)
    val footnote = style(13, 18)
}

@Composable
fun Text(
    text: String,
    modifier: Modifier = Modifier,
    style: TextStyle = Type.body,
    color: Color = LocalPalette.current.ink,
    align: TextAlign = TextAlign.Unspecified,
    maxLines: Int = Int.MAX_VALUE,
    shrink: Boolean = false,
) = BasicText(
    text, modifier, style.merge(fontFamily = LocalFonts.current.of(style.fontWeight), textAlign = align), color = { color },
    maxLines = maxLines, overflow = TextOverflow.Ellipsis,
    autoSize = if (shrink) TextAutoSize.StepBased(minFontSize = 11.sp, maxFontSize = style.fontSize) else null,
)

/** [Text] with its `<b>` kept: words from [Context.getText]. */
@Composable
fun RichText(
    text: CharSequence,
    modifier: Modifier = Modifier,
    style: TextStyle = Type.body,
    color: Color = LocalPalette.current.ink,
    align: TextAlign = TextAlign.Unspecified,
) {
    val fonts = LocalFonts.current
    // A span is set in a font of its own weight: see Fonts.
    val bold = SpanStyle(fontWeight = FontWeight.SemiBold, fontFamily = fonts.of(FontWeight.SemiBold))
    val words = remember(text, fonts) {
        buildAnnotatedString {
            append(text.toString())
            if (text is Spanned) for (span in text.getSpans(0, text.length, StyleSpan::class.java)) {
                if (span.style and Typeface.BOLD != 0) addStyle(bold, text.getSpanStart(span), text.getSpanEnd(span))
            }
        }
    }
    BasicText(
        words, modifier, style.merge(fontFamily = fonts.of(style.fontWeight), textAlign = align), color = { color },
    )
}

@Composable
fun IdroidTheme(dark: Boolean, content: @Composable () -> Unit) = CompositionLocalProvider(
    LocalPalette provides if (dark) Palette.Dark else Palette.Light,
    LocalFonts provides Fonts.get(LocalContext.current),
    LocalIndication provides Press(if (dark) Palette.Dark.fill else Palette.Light.fill),
    content = content,
)

/** What a finger does to a row or a button: grey at once, and gone softly. No ripple. */
private data class Press(val color: Color) : IndicationNodeFactory {
    override fun create(interactionSource: InteractionSource): DelegatableNode = Node(interactionSource, color)

    private class Node(val source: InteractionSource, val color: Color) : Modifier.Node(), DrawModifierNode {
        private val shown = Animatable(0f)

        override fun onAttach() {
            coroutineScope.launch {
                source.interactions.collect {
                    when (it) {
                        is PressInteraction.Press -> launch { shown.animateTo(1f, snap()) }
                        is PressInteraction.Release, is PressInteraction.Cancel ->
                            launch { shown.animateTo(0f, tween(260)) }
                    }
                }
            }
        }

        override fun ContentDrawScope.draw() {
            drawContent()
            if (shown.value > 0f) drawRect(color, alpha = shown.value)
        }
    }
}
