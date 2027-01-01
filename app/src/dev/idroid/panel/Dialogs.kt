// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.content.ContextWrapper
import android.content.DialogInterface
import android.content.res.ColorStateList
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.InsetDrawable
import android.os.Build
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.view.accessibility.AccessibilityNodeInfo
import android.widget.Button
import android.widget.CompoundButton
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.RadioButton
import android.widget.ScrollView
import android.widget.TextView
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import dev.idroid.panel.ui.Palette
import dev.idroid.panel.ui.dp
import dev.idroid.panel.ui.label
import dev.idroid.panel.ui.pressed
import dev.idroid.panel.ui.shape
import dev.idroid.panel.ui.typeface

/**
 * The dialogs of the screens that are not Compose: the kit's alert (ui/Overlay.kt, whose sizes and
 * colours these are) as a window of its own, so that it can also stand over a running iOS.
 *
 * One with two buttons asks something, and has a main one. A list, and one with three buttons, offers
 * ways to go on: none is the main one, and the negative button, which goes no way, is a cross beside
 * the title.
 */
object Dialogs {
    @JvmStatic
    fun builder(context: Context) = Builder(context, false)

    /**
     * For what is longer to read, or comes unasked: a sheet from below, with the negative button as
     * the cross, the positive one over the whole width and the neutral one as words below it.
     */
    @JvmStatic
    fun sheet(context: Context) = Builder(context, true)

    /** Marks a button of a dialog as one that deletes something or stops a running system. */
    @JvmStatic
    @JvmOverloads
    fun danger(dialog: Modal, which: Int = DialogInterface.BUTTON_POSITIVE) = dialog.apply { danger(which) }

    /** A field for text, for [Builder.setView]. */
    @JvmStatic
    fun field(context: Context) = EditText(context).apply {
        val palette = palette(context)
        val shape = shape(palette.fill, dp(14))
        typeface = typeface(context, 400)
        setTextSize(TypedValue.COMPLEX_UNIT_SP, 17f)
        setTextColor(palette.ink.toArgb())
        setHintTextColor(palette.secondary.toArgb())
        background = shape
        minimumHeight = dp(50)
        setPadding(dp(14), dp(10), dp(14), dp(10))
        if (Build.VERSION.SDK_INT >= 29) {
            textCursorDrawable = GradientDrawable().apply {
                setColor(palette.tint.toArgb())
                setSize(dp(2), 0)
            }
        }
        setOnFocusChangeListener { _, focused -> shape.setStroke(if (focused) dp(2) else 0, palette.tint.toArgb()) }
    }

    /** A quiet button of a field's height, to stand beside one. */
    @JvmStatic
    fun button(context: Context, label: Int, onClick: View.OnClickListener) =
        button(context, context.getString(label), 50, onClick).apply {
            val palette = palette(context)
            paint(this, palette, palette.fill, palette.tint, dp(14))
        }

    private fun button(context: Context, label: CharSequence, height: Int, onClick: View.OnClickListener) =
        Button(context).apply {
            text = label
            isAllCaps = false
            typeface = typeface(context, 600)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 16f)
            stateListAnimator = null
            minWidth = 0
            minimumWidth = 0
            minHeight = dp(height)
            minimumHeight = dp(height)
            setPadding(dp(16), dp(8), dp(16), dp(8))
            setOnClickListener(onClick)
        }

    private fun paint(button: Button, palette: Palette, fill: Color, ink: Color, radius: Int) {
        button.setTextColor(orDisabled(ink))
        button.background = pressed(palette, shape(fill, radius).apply { color = orDisabled(fill) })
    }

    private fun orDisabled(color: Color) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf()),
        intArrayOf(color.copy(alpha = color.alpha * .45f).toArgb(), color.toArgb()),
    )

    class Builder internal constructor(private val context: Context, internal val sheet: Boolean) {
        internal class Action(val label: CharSequence, val onClick: DialogInterface.OnClickListener?)
        internal class Item(val label: CharSequence, val detail: CharSequence?)

        internal var title: CharSequence? = null
        internal var message: CharSequence? = null
        internal var view: View? = null
        internal var items: List<Item>? = null
        internal var chosen: Int? = null
        internal var onItem: DialogInterface.OnClickListener? = null
        internal var positive: Action? = null
        internal var negative: Action? = null
        internal var neutral: Action? = null
        internal var cancelable = true
        internal var onCancel: DialogInterface.OnCancelListener? = null

        fun setTitle(text: Int) = setTitle(context.getString(text))
        fun setTitle(text: CharSequence?) = apply { title = text }
        fun setMessage(text: Int) = setMessage(context.getString(text))
        fun setMessage(text: CharSequence?) = apply { message = text }
        fun setView(content: View) = apply { view = content }
        fun setCancelable(can: Boolean) = apply { cancelable = can }
        fun setOnCancelListener(listener: DialogInterface.OnCancelListener) = apply { onCancel = listener }

        /** Rows, one of which is an answer; what an entry of [details] says stands small below its label. */
        @JvmOverloads
        fun setItems(
            labels: Array<out CharSequence>, details: Array<out CharSequence?>? = null,
            listener: DialogInterface.OnClickListener,
        ) = apply {
            items = labels.mapIndexed { i, label -> Item(label, details?.get(i)) }
            onItem = listener
        }

        /** [setItems] of which one is in effect now. */
        fun setChoices(labels: Array<out CharSequence>, now: Int, listener: DialogInterface.OnClickListener) =
            setItems(labels, null, listener).apply { chosen = now }

        /** The main button. */
        fun setPositiveButton(label: Int, listener: DialogInterface.OnClickListener?) =
            setPositiveButton(context.getString(label), listener)
        fun setPositiveButton(label: CharSequence, listener: DialogInterface.OnClickListener?) =
            apply { positive = Action(label, listener) }
        fun setNegativeButton(label: Int, listener: DialogInterface.OnClickListener?) =
            setNegativeButton(context.getString(label), listener)
        fun setNegativeButton(label: CharSequence, listener: DialogInterface.OnClickListener?) =
            apply { negative = Action(label, listener) }
        fun setNeutralButton(label: Int, listener: DialogInterface.OnClickListener?) =
            setNeutralButton(context.getString(label), listener)
        fun setNeutralButton(label: CharSequence, listener: DialogInterface.OnClickListener?) =
            apply { neutral = Action(label, listener) }

        fun create() = Modal(context, this)
        fun show() = create().apply { show() }
    }

    class Modal internal constructor(context: Context, b: Builder) :
        Dialog(context, R.style.Idroid_Dialog_Transparent) {
        // The activity's own context: the dialog's has the dialog theme's colours.
        private val from = context
        private val palette = palette(context)
        private val sheet = b.sheet
        private val titleView = if (sheet) text(b.title, 24f, 31f, 700) else text(b.title, 18f, 25f, 700)
        private val messageView = text(b.message, 15f, 21f, 400)
        private val positive = b.positive?.let { button(it, DialogInterface.BUTTON_POSITIVE) }
        private val neutral = b.neutral?.let { button(it, DialogInterface.BUTTON_NEUTRAL) }
        private val menu = !sheet && b.positive != null && b.negative != null && b.neutral != null
        private val crossed = sheet || menu || b.items != null
        private val negative = if (crossed) cross(b.negative)
            else b.negative?.let { button(it, DialogInterface.BUTTON_NEGATIVE) }

        init {
            setCancelable(b.cancelable)
            b.onCancel?.let { setOnCancelListener(it) }
            activity(context)?.let { setOwnerActivity(it) }
            if (Build.VERSION.SDK_INT >= 28) titleView.isAccessibilityHeading = true
            messageView.id = android.R.id.message
            for (quiet in listOf(positive, neutral, negative.takeIf { !crossed })) quiet?.let { paint(it, palette.fill, palette.ink) }
            if (!menu) positive?.let { paint(it, Palette.Action, Color.White) }
            if (sheet) neutral?.let { paint(it, Color.Transparent, palette.tint) }

            val card = Card(context, if (sheet) 480 else 340).apply {
                background = shape(palette.solidGlass, dp(34)).apply { setStroke(dp(1), palette.separator.toArgb()) }
                clipToOutline = true
                elevation = dp(12).toFloat()
                setPadding(dp(16), dp(16), dp(16), dp(16))
            }
            val body = column()
            // Beside the cross the title stays while the rest scrolls; else it belongs to the words.
            if (negative == null || !crossed) body.addView(titleView, below(dp(8), dp(8))) else card.addView(
                LinearLayout(context).apply {
                    isBaselineAligned = false
                    addView(titleView, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f).apply {
                        topMargin = dp(if (sheet) 6 else 9)
                        marginStart = dp(8)
                        marginEnd = dp(8)
                    })
                    addView(negative, LinearLayout.LayoutParams(dp(44), dp(44)))
                },
            )
            body.addView(messageView, below(dp(8), dp(8)))
            b.view?.let {
                (it.parent as? ViewGroup)?.removeView(it)
                dress(it)
                body.addView(it, below(dp(14), dp(8)))
            }
            b.items?.let { body.addView(list(it, b), below(dp(14), 0)) }
            val scroll = ScrollView(context).apply {
                isVerticalScrollBarEnabled = false
                // Says that there is more than fits.
                isVerticalFadingEdgeEnabled = true
                setFadingEdgeLength(dp(20))
                addView(body, FrameLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT))
            }
            // The weight takes only what is missing: the buttons keep their height in a low window.
            card.addView(scroll, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT, 1f))
            val buttons = listOfNotNull(if (crossed) null else negative, neutral, positive)
            if (buttons.isEmpty()) body.setPadding(0, 0, 0, dp(if (b.items == null) 8 else 0)) else {
                // The height of a phone on its side is for the words.
                val low = context.resources.configuration.screenHeightDp < 480
                val bar = Buttons(context, dp(if (sheet && !low) 4 else 10), besides = !menu && (!sheet || low))
                for (button in buttons) bar.addView(button)
                card.addView(bar, below(dp(18), 0))
            }

            setContentView(FrameLayout(context).apply {
                clipToPadding = false
                if (sheet) setPadding(dp(8), dp(24), dp(8), dp(8)) else setPadding(dp(36), dp(24), dp(36), dp(24))
                setOnClickListener { if (b.cancelable) cancel() }
                isFocusable = false
                importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
                addView(card, FrameLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT, Gravity.CENTER))
            })
            window?.apply {
                setLayout(MATCH_PARENT, WRAP_CONTENT)
                setGravity(if (sheet) Gravity.BOTTOM else Gravity.CENTER)
                if (sheet) setWindowAnimations(R.style.Animation_Idroid_Sheet)
                addFlags(android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND)
                setDimAmount(.32f)
            }
        }

        fun getButton(which: Int) = when (which) {
            DialogInterface.BUTTON_POSITIVE -> positive
            DialogInterface.BUTTON_NEGATIVE -> negative
            DialogInterface.BUTTON_NEUTRAL -> neutral
            else -> null
        }

        override fun setTitle(title: CharSequence?) = titleView.say(title)

        fun setMessage(message: CharSequence?) = messageView.say(message)

        internal fun danger(which: Int) {
            val button = getButton(which) ?: return
            if (button === positive && !menu) paint(button, Palette.DangerAction, Color.White)
            else paint(button, palette.fill, palette.danger)
        }

        private fun answer(listener: DialogInterface.OnClickListener?, which: Int) {
            if (!isShowing) return  // a second touch while it fades
            dismiss()
            listener?.onClick(this, which)
        }

        private fun text(text: CharSequence?, size: Float, line: Float, weight: Int, color: Color = palette.ink) =
            label(from, null, size, line, weight, color).apply { say(text) }

        private fun TextView.say(words: CharSequence?) {
            text = words
            visibility = if (words.isNullOrEmpty()) View.GONE else View.VISIBLE
        }

        private fun button(action: Builder.Action, which: Int) =
            button(from, action.label, 48) { answer(action.onClick, which) }

        /** Of a finger's size, and drawn smaller. */
        private fun cross(action: Builder.Action?) = button(
            action ?: Builder.Action(from.getString(android.R.string.cancel), null), DialogInterface.BUTTON_NEGATIVE,
        ).apply {
            contentDescription = text
            text = null
            minHeight = 0
            minimumHeight = 0
            setPadding(0, 0, 0, 0)
            background = InsetDrawable(pressed(palette, shape(palette.fill, dp(18))), dp(4))
            val sign = context.getDrawable(R.drawable.ic_ui_close)!!.mutate().apply { setTint(palette.secondary.toArgb()) }
            foreground = InsetDrawable(sign, dp(13))
        }

        private fun paint(button: Button, fill: Color, ink: Color) = paint(button, palette, fill, ink, button.dp(24))

        private fun list(items: List<Builder.Item>, b: Builder) = column().apply {
            background = shape(palette.fill, dp(20))
            clipToOutline = true
            items.forEachIndexed { i, item ->
                if (i > 0) {
                    val line = View(from).apply { setBackgroundColor(palette.separator.toArgb()) }
                    addView(line, LinearLayout.LayoutParams(MATCH_PARENT, 1).apply {
                        marginStart = dp(16)
                        marginEnd = dp(16)
                    })
                }
                addView(row(item, if (b.chosen == null) null else i == b.chosen) { answer(b.onItem, i) })
            }
        }

        /** [chosen]: null in a list of which none is in effect. */
        private fun row(item: Builder.Item, chosen: Boolean?, onClick: () -> Unit) = LinearLayout(from).apply {
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(50)
            setPadding(dp(16), dp(9), dp(16), dp(9))
            background = pressed(palette, null)
            setOnClickListener { onClick() }
            addView(column().apply {
                addView(text(item.label, 17f, 23f, 400))
                item.detail?.let { addView(text(it, 13f, 18f, 400, palette.secondary)) }
            }, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
            if (chosen == null) return@apply
            if (chosen) addView(ImageView(from).apply {
                setImageResource(R.drawable.ic_ui_check)
                setColorFilter(palette.tint.toArgb())
            }, LinearLayout.LayoutParams(dp(20), dp(20)).apply { marginStart = dp(10) })
            accessibilityDelegate = object : View.AccessibilityDelegate() {
                override fun onInitializeAccessibilityNodeInfo(host: View, info: AccessibilityNodeInfo) {
                    super.onInitializeAccessibilityNodeInfo(host, info)
                    info.className = RadioButton::class.java.name
                    info.isCheckable = true
                    @Suppress("DEPRECATION")
                    info.isChecked = chosen
                }
            }
        }

        /** What a caller made itself, in the dialog's font and colours. */
        private fun dress(view: View) {
            when (view) {
                is TextView -> {
                    if (view.typeface != Typeface.MONOSPACE)
                        view.typeface = typeface(from, if (view.typeface?.isBold == true) 600 else 400)
                    if (view is CompoundButton) view.buttonTintList = ColorStateList(
                        arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()),
                        intArrayOf(palette.tint.toArgb(), palette.secondary.toArgb()),
                    )
                }
                is ProgressBar -> {
                    view.progressTintList = ColorStateList.valueOf(palette.tint.toArgb())
                    view.indeterminateTintList = view.progressTintList
                }
                is ViewGroup -> for (i in 0 until view.childCount) dress(view.getChildAt(i))
            }
        }

        private fun dp(value: Int) = from.dp(value)

        private fun column() = LinearLayout(from).apply { orientation = LinearLayout.VERTICAL }

        private fun below(top: Int, sides: Int) = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply {
            topMargin = top
            marginStart = sides
            marginEnd = sides
        }
    }

    /** No wider than is good to read, and in the middle of what is left. */
    private class Card(context: Context, private val widest: Int) : LinearLayout(context) {
        init {
            orientation = VERTICAL
            isClickable = true  // a touch on it is none beside it
            isFocusable = false
            importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
        }

        override fun onMeasure(width: Int, height: Int) =
            super.onMeasure(MeasureSpec.makeMeasureSpec(MeasureSpec.getSize(width).coerceAtMost(dp(widest)), MeasureSpec.EXACTLY), height)
    }

    /**
     * Buttons of one width: beside each other if [besides], and none has words that need more; else
     * one above the other, the last, which is the main one, on top.
     */
    private class Buttons(context: Context, private val gap: Int, private val besides: Boolean) : ViewGroup(context) {
        private var beside = false

        override fun onMeasure(widthSpec: Int, heightSpec: Int) {
            val width = MeasureSpec.getSize(widthSpec)
            val any = MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED)
            val slot = (width - gap * (childCount - 1)) / childCount
            val all = List(childCount, ::getChildAt)
            beside = besides && all.all { it.measure(any, any); it.measuredWidth <= slot }
            val each = MeasureSpec.makeMeasureSpec(if (beside) slot else width, MeasureSpec.EXACTLY)
            for (button in all) button.measure(each, any)
            setMeasuredDimension(width, if (beside) all.maxOf { it.measuredHeight }
                else all.sumOf { it.measuredHeight } + gap * (childCount - 1))
        }

        override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
            val all = List(childCount, ::getChildAt)
            var at = 0
            for (button in if (beside && layoutDirection == LAYOUT_DIRECTION_LTR) all else all.reversed()) {
                val x = if (beside) at else 0
                val y = if (beside) 0 else at
                button.layout(x, y, x + button.measuredWidth, y + button.measuredHeight)
                at += gap + if (beside) button.measuredWidth else button.measuredHeight
            }
        }
    }

    internal fun palette(context: Context) = if (ThemePrefs.isDark(context)) Palette.Dark else Palette.Light

    private fun activity(context: Context): Activity? {
        var at: Context? = context
        while (at is ContextWrapper) {
            if (at is Activity) return at
            at = at.baseContext
        }
        return null
    }
}
