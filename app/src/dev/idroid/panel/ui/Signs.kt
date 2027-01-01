// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.withTransform
import androidx.compose.ui.graphics.vector.PathParser
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.LayoutDirection

/** iDroid's own line drawings, on a square of 24. [turns]: points the other way where text runs right to left. */
enum class Signs(internal val path: String, internal val weight: Float = 1.9f, internal val turns: Boolean = false) {
    Back("M14.5 5 7.5 12l7 7", 2.3f, turns = true),
    Check("m5 12.5 4.5 4.5L19 7.5", 2.6f),
    UpDown("m8 9.5 4-4 4 4M8 14.5l4 4 4-4", 2.1f),
    Next("m9 5 7 7-7 7", 2.4f, turns = true),
    Warning("M12 3.5 21.5 20h-19zM12 10v4.5M12 17.3h.01", 2.1f),
    Phone("M9.1 2.5h5.8a2.6 2.6 0 0 1 2.6 2.6v13.8a2.6 2.6 0 0 1-2.6 2.6h-5.8a2.6 2.6 0 0 1-2.6-2.6v-13.8a2.6 2.6 0 0 1 2.6-2.6zM10.5 18.6h3"),
    Tablet("M6.4 2.8h11.2a2.4 2.4 0 0 1 2.4 2.4v13.6a2.4 2.4 0 0 1-2.4 2.4h-11.2a2.4 2.4 0 0 1-2.4-2.4v-13.6a2.4 2.4 0 0 1 2.4-2.4zM10.5 18.4h3"),
    Laptop("M6.3 4.5h11.4a1.8 1.8 0 0 1 1.8 1.8v6.9a1.8 1.8 0 0 1-1.8 1.8h-11.4a1.8 1.8 0 0 1-1.8-1.8v-6.9a1.8 1.8 0 0 1 1.8-1.8zM2.5 18.8h19"),
    Watch("M9.5 6.5h5a3 3 0 0 1 3 3v5a3 3 0 0 1-3 3h-5a3 3 0 0 1-3-3v-5a3 3 0 0 1 3-3zM8.7 6.3 9.3 2.8h5.4l.6 3.5M8.7 17.7l.6 3.5h5.4l.6-3.5"),
    Tv("M4.7 4.5h14.6a2.2 2.2 0 0 1 2.2 2.2v8.1a2.2 2.2 0 0 1-2.2 2.2h-14.6a2.2 2.2 0 0 1-2.2-2.2v-8.1a2.2 2.2 0 0 1 2.2-2.2zM8 20.5h8"),
    Square("M7.9 3h8.2a3.4 3.4 0 0 1 3.4 3.4v8.2a3.4 3.4 0 0 1-3.4 3.4h-8.2a3.4 3.4 0 0 1-3.4-3.4v-8.2a3.4 3.4 0 0 1 3.4-3.4zM8.5 21.3h7"),
    Goggles("M6.2 6.8h11.6a4.2 4.2 0 0 1 4.2 4.2v2a4.2 4.2 0 0 1-4.2 4.2h-1.2c-2 0-2.6-2.2-4.6-2.2s-2.6 2.2-4.6 2.2H6.2A4.2 4.2 0 0 1 2 13v-2a4.2 4.2 0 0 1 4.2-4.2z"),
    More("M5.5 12h.01M12 12h.01M18.5 12h.01", 3.4f),
    Processor("M8.4 6h7.2a2.4 2.4 0 0 1 2.4 2.4v7.2a2.4 2.4 0 0 1-2.4 2.4h-7.2a2.4 2.4 0 0 1-2.4-2.4v-7.2a2.4 2.4 0 0 1 2.4-2.4zM10.6 9.8h2.8a0.8 0.8 0 0 1 0.8 0.8v2.8a0.8 0.8 0 0 1-0.8 0.8h-2.8a0.8 0.8 0 0 1-0.8-0.8v-2.8a0.8 0.8 0 0 1 0.8-0.8zM9.5 6V3M14.5 6V3M9.5 21v-3M14.5 21v-3M6 9.5H3M6 14.5H3M21 9.5h-3M21 14.5h-3"),
    Kernel("m12 3 8.5 4.6L12 12.2 3.5 7.6zM3.5 12l8.5 4.6 8.5-4.6M3.5 16.4 12 21l8.5-4.6"),
    Memory("M5 7h14a2 2 0 0 1 2 2v6a2 2 0 0 1-2 2h-14a2 2 0 0 1-2-2v-6a2 2 0 0 1 2-2zM7 10.5v3M11 10.5v3M15 10.5v3M7 17v2.5M12 17v2.5M17 17v2.5"),
    Disk("M5.2 12.5h13.6a2.2 2.2 0 0 1 2.2 2.2v3.1a2.2 2.2 0 0 1-2.2 2.2h-13.6a2.2 2.2 0 0 1-2.2-2.2v-3.1a2.2 2.2 0 0 1 2.2-2.2zM4 13l2.6-7.2A2 2 0 0 1 8.5 4.5h7a2 2 0 0 1 1.9 1.3L20 13M16.8 16.3h.01"),
    Graphics("M12 2.8 20.2 7.4v9.2L12 21.2l-8.2-4.6V7.4zM12 12l8-4.5M12 12v9M12 12 4 7.5"),
    Shield("M12 3 4.5 5.8v5.7c0 4.6 3.2 7.8 7.5 9.5 4.3-1.7 7.5-4.9 7.5-9.5V5.8z"),
    Processes("M6.5 8.5h6a3 3 0 0 1 3 3v6a3 3 0 0 1-3 3h-6a3 3 0 0 1-3-3v-6a3 3 0 0 1 3-3zM8.5 5.5a2 2 0 0 1 2-2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2"),
    Battery("M5.1 7.5h10.8a2.6 2.6 0 0 1 2.6 2.6v3.8a2.6 2.6 0 0 1-2.6 2.6h-10.8a2.6 2.6 0 0 1-2.6-2.6v-3.8a2.6 2.6 0 0 1 2.6-2.6zM21.3 10.8v2.4M5.5 10.5v3M8.5 10.5v3"),
    Plug("M8.5 3v5M15.5 3v5M5.5 8h13v3.5a6.5 6.5 0 0 1-13 0zM12 18v3"),
    File("M13.5 3H7.5a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h9a2 2 0 0 0 2-2V8zM13.5 3v5h5"),
    Download("M3 12a9 9 0 1 0 18 0a9 9 0 1 0-18 0zM12 7.5v8.6M8.4 12.7l3.6 3.5 3.6-3.5"),
    Connections("M12 3v11M7.5 10 12 14.5 16.5 10M4 20.5h16"),
    Copy("M11 8.5h7a2.5 2.5 0 0 1 2.5 2.5v7a2.5 2.5 0 0 1-2.5 2.5h-7a2.5 2.5 0 0 1-2.5-2.5v-7a2.5 2.5 0 0 1 2.5-2.5zM5.5 15.5a2 2 0 0 1-2-2v-8a2 2 0 0 1 2-2h8a2 2 0 0 1 2 2"),
    Eye("M2.5 12S6 5.5 12 5.5 21.5 12 21.5 12 18 18.5 12 18.5 2.5 12 2.5 12zM9.2 12a2.8 2.8 0 1 0 5.6 0a2.8 2.8 0 1 0-5.6 0z"),
    Hand("M9.5 11.5V5.3a1.7 1.7 0 0 1 3.4 0v5.2l4.7 1.1a2.4 2.4 0 0 1 1.8 2.7l-.6 3.7a3.4 3.4 0 0 1-3.3 2.8h-3a4 4 0 0 1-3.2-1.6L5.8 14.7a1.6 1.6 0 0 1 2.4-2z"),
    Keyboard("M4.9 6h14.2a2.4 2.4 0 0 1 2.4 2.4v7.2a2.4 2.4 0 0 1-2.4 2.4h-14.2a2.4 2.4 0 0 1-2.4-2.4v-7.2a2.4 2.4 0 0 1 2.4-2.4zM6.5 10h.01M10.2 10h.01M13.8 10h.01M17.5 10h.01M8 14.2h8"),
    Person("M8 8a4 4 0 1 0 8 0a4 4 0 1 0-8 0zM4.5 20.5c.8-3.8 3.7-6 7.5-6s6.7 2.2 7.5 6"),
    Computer("M5 4h14a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2h-14a2 2 0 0 1-2-2v-8a2 2 0 0 1 2-2zM9 20.5h6M12 16v4.5"),
    Search("M4 10.8a6.8 6.8 0 1 0 13.6 0a6.8 6.8 0 1 0-13.6 0zM16 16l4.5 4.5", 2.2f),
    Cross("M6.5 6.5 17.5 17.5M17.5 6.5 6.5 17.5", 2.3f),
    Sun("M8 12a4 4 0 1 0 8 0a4 4 0 1 0-8 0zM12 2.8v2M12 19.2v2M2.8 12h2M19.2 12h2M5.5 5.5l1.4 1.4M17.1 17.1l1.4 1.4M5.5 18.5l1.4-1.4M17.1 6.9l1.4-1.4"),
    Apps("M5.6 4h2.8a1.6 1.6 0 0 1 1.6 1.6v2.8a1.6 1.6 0 0 1-1.6 1.6H5.6A1.6 1.6 0 0 1 4 8.4V5.6A1.6 1.6 0 0 1 5.6 4zM15.6 4h2.8A1.6 1.6 0 0 1 20 5.6v2.8a1.6 1.6 0 0 1-1.6 1.6h-2.8A1.6 1.6 0 0 1 14 8.4V5.6A1.6 1.6 0 0 1 15.6 4zM5.6 14h2.8a1.6 1.6 0 0 1 1.6 1.6v2.8A1.6 1.6 0 0 1 8.4 20H5.6A1.6 1.6 0 0 1 4 18.4v-2.8A1.6 1.6 0 0 1 5.6 14zM15.6 14h2.8a1.6 1.6 0 0 1 1.6 1.6v2.8a1.6 1.6 0 0 1-1.6 1.6h-2.8a1.6 1.6 0 0 1-1.6-1.6v-2.8a1.6 1.6 0 0 1 1.6-1.6z"),
    Camera("M4.6 7.5h2.6l1.5-2.4h6.6l1.5 2.4h2.6a2 2 0 0 1 2 2v7.9a2 2 0 0 1-2 2H4.6a2 2 0 0 1-2-2V9.5a2 2 0 0 1 2-2zM8.6 13.2a3.4 3.4 0 1 0 6.8 0a3.4 3.4 0 1 0-6.8 0z"),
    Globe("M3 12a9 9 0 1 0 18 0a9 9 0 1 0-18 0zM3.3 12h17.4M12 3c2.6 2.5 3.9 5.5 3.9 9s-1.3 6.5-3.9 9c-2.6-2.5-3.9-5.5-3.9-9S9.4 5.5 12 3z"),
    Speech("M6 4.5h12a2.8 2.8 0 0 1 2.8 2.8v6.9A2.8 2.8 0 0 1 18 17h-5.5l-4.7 3.7V17H6a2.8 2.8 0 0 1-2.8-2.8V7.3A2.8 2.8 0 0 1 6 4.5zM8 10.8h.01M12 10.8h.01M16 10.8h.01"),
    Info("M3 12a9 9 0 1 0 18 0a9 9 0 1 0-18 0zM12 11v5.5M12 7.7h.01", 2.1f),
    Power("M12 3.5v8M7.3 6.3a7.5 7.5 0 1 0 9.4 0", 2.2f),
    Box("M12 3 20 7v10l-8 4-8-4V7zM4 7l8 4 8-4M12 11v10M8 5l8 4"),
    Trash("M4 6.5h16M9.5 6.5V4h5v2.5M6.5 6.5 7.3 20h9.4l.8-13.5M10.2 10.5v6M13.8 10.5v6"),
}

@Composable
fun Sign(sign: Signs, size: Dp, color: Color, modifier: Modifier = Modifier) {
    val path = remember(sign) { PathParser().parsePathString(sign.path).toPath() }
    val flip = sign.turns && LocalLayoutDirection.current == LayoutDirection.Rtl
    Spacer(
        modifier.size(size).drawBehind {
            val scale = this.size.width / 24
            withTransform({
                scale(if (flip) -scale else scale, scale, androidx.compose.ui.geometry.Offset.Zero)
                if (flip) translate(-24f, 0f)
            }) {
                drawPath(path, color, style = Stroke(sign.weight, cap = StrokeCap.Round, join = StrokeJoin.Round))
            }
        },
    )
}
