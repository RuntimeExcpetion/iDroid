// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.updateTransition
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Fill
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.translate
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.unit.dp
import dev.idroid.panel.ui.LocalPalette

/** A device's outline, in dp: its front, how round that is, the edge around the screen, and where its middle is. */
private class Outline(val width: Float, val height: Float, val corner: Float, val edge: Float, val y: Float)

private fun outline(d: Device) = when (d) {
    Device.PHONE -> Outline(94f, 192f, 19f, 4f, 0f)
    Device.PAD -> Outline(132f, 192f, 13f, 8f, 0f)
    Device.MAC -> Outline(224f, 146f, 9f, 6f, -12f)
    Device.WATCH -> Outline(106f, 124f, 33f, 7f, 0f)
    Device.TV -> Outline(256f, 150f, 6f, 3f, -12f)
    Device.HOMEVIEW -> Outline(150f, 150f, 27f, 8f, -12f)
    Device.VISION -> Outline(236f, 118f, 54f, 7f, 0f)
}

/** The side of the logo's picture. The logo is its middle half, and so as small as at a real start. */
private val LOGO = 50.dp

/**
 * The chosen device as it starts: the boot's logo on its screen, which is light on a light page.
 * Another choice changes the one into the other. What only some have (a notch, a keyboard, a band,
 * a foot) comes out of the outline.
 */
@Composable
internal fun DevicePicture(device: Device) {
    val dark = LocalPalette.current.dark
    val logo = painterResource(R.drawable.ic_launcher_foreground)
    val change = updateTransition(device, label = "device")

    @Composable
    fun value(name: String, of: (Device) -> Float) =
        change.animateFloat({ spring(.82f, 260f) }, label = name) { of(it) }

    @Composable
    fun part(vararg of: Device) = value("part") { if (it in of) 1f else 0f }

    val width by value("width") { outline(it).width }
    val height by value("height") { outline(it).height }
    val corner by value("corner") { outline(it).corner }
    val edge by value("edge") { outline(it).edge }
    val y by value("y") { outline(it).y }
    val notch by part(Device.PHONE)
    val keyboard by part(Device.MAC)
    val band by part(Device.WATCH)
    val foot by part(Device.TV, Device.HOMEVIEW)
    val body = if (dark) Color(0xFF3A3D47) else Color(0xFFBFC4CF)
    val behind = if (dark) Color(0xFF282A31) else Color(0xFFD5D8E0)
    val screen = if (dark) Color(0xFF050807) else Color.White
    Canvas(Modifier.padding(bottom = 20.dp).size(280.dp, 196.dp)) {
        fun box(color: Color, x: Float, y: Float, w: Float, h: Float, r: Float, line: Float = 0f) = drawRoundRect(
            color, Offset(center.x + (x - w / 2).dp.toPx(), center.y + (y - h / 2).dp.toPx()),
            Size(w.dp.toPx(), h.dp.toPx()), CornerRadius(r.coerceAtLeast(0f).dp.toPx()),
            if (line > 0) Stroke(line.dp.toPx()) else Fill,
        )
        val low = y + height / 2
        if (band > .01f) box(behind, 0f, y, 74f, height + 68f * band, 14f)
        if (foot > .01f) {
            box(behind, 0f, low + 8f * foot, 34f, 22f * foot, 2f)
            box(behind, 0f, low + 18f * foot, 96f * foot, 6f, 3f)
        }
        box(body, 0f, y, width, height, corner)
        if (band > .01f) box(body, width / 2 + 2f, y - 18f, 7f * band, 26f, 3f)
        if (keyboard > .01f) box(behind, 0f, low + 5f, (width + 44f) * keyboard, 10f, 5f)
        box(screen, 0f, y, width - 2 * edge, height - 2 * edge, corner - edge)
        if (notch > .01f) box(body, 0f, y - height / 2 + edge + 2.5f, 34f * notch, 7f, 3.5f)
        val side = LOGO.toPx()
        translate(center.x - side / 2, center.y + y.dp.toPx() - side / 2) { with(logo) { draw(Size(side, side)) } }
    }
}
