package com.lar.runner.ui

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.os.Build
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView

/**
 * Material 3 Expressive design system tokens with automatic Android 12+ Material You
 * dynamic wallpaper color extraction (`system_accent1_*` / `system_neutral1_*`) and
 * curated dark-mode expressive fallbacks.
 */
class M3ExpressiveTheme(context: Context) {
    val surface: Int
    val surfaceContainerLow: Int
    val surfaceContainer: Int
    val surfaceContainerHigh: Int
    val surfaceContainerHighest: Int
    val primary: Int
    val onPrimary: Int
    val primaryContainer: Int
    val onPrimaryContainer: Int
    val secondaryContainer: Int
    val onSecondaryContainer: Int
    val tertiaryContainer: Int
    val onTertiaryContainer: Int
    val errorContainer: Int
    val onErrorContainer: Int
    val onSurface: Int
    val onSurfaceVariant: Int
    val outlineVariant: Int

    private val density: Float = context.resources.displayMetrics.density

    init {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            surface = Color.parseColor("#111116")
            surfaceContainerLow = Color.parseColor("#181820")
            surfaceContainer = Color.parseColor("#1F1E28")
            surfaceContainerHigh = Color.parseColor("#292836")
            surfaceContainerHighest = Color.parseColor("#353445")
            primary = safeColor(context, android.R.color.system_accent1_200, "#C3C0FF")
            onPrimary = safeColor(context, android.R.color.system_accent1_800, "#241D73")
            primaryContainer = safeColor(context, android.R.color.system_accent1_700, "#3C368A")
            onPrimaryContainer = safeColor(context, android.R.color.system_accent1_100, "#E4E0FF")
            secondaryContainer = safeColor(context, android.R.color.system_accent2_700, "#37354D")
            onSecondaryContainer = safeColor(context, android.R.color.system_accent2_100, "#E2DEF6")
            tertiaryContainer = safeColor(context, android.R.color.system_accent3_700, "#214A3E")
            onTertiaryContainer = safeColor(context, android.R.color.system_accent3_100, "#BCEEE0")
            errorContainer = Color.parseColor("#5C1C26")
            onErrorContainer = Color.parseColor("#FFDAD9")
            onSurface = Color.parseColor("#F1EFF8")
            onSurfaceVariant = Color.parseColor("#B5B1C7")
            outlineVariant = Color.parseColor("#38364A")
        } else {
            surface = Color.parseColor("#111116")
            surfaceContainerLow = Color.parseColor("#181820")
            surfaceContainer = Color.parseColor("#1F1E28")
            surfaceContainerHigh = Color.parseColor("#292836")
            surfaceContainerHighest = Color.parseColor("#353445")
            primary = Color.parseColor("#C3C0FF")
            onPrimary = Color.parseColor("#241D73")
            primaryContainer = Color.parseColor("#3C368A")
            onPrimaryContainer = Color.parseColor("#E4E0FF")
            secondaryContainer = Color.parseColor("#37354D")
            onSecondaryContainer = Color.parseColor("#E2DEF6")
            tertiaryContainer = Color.parseColor("#214A3E")
            onTertiaryContainer = Color.parseColor("#BCEEE0")
            errorContainer = Color.parseColor("#5C1C26")
            onErrorContainer = Color.parseColor("#FFDAD9")
            onSurface = Color.parseColor("#F1EFF8")
            onSurfaceVariant = Color.parseColor("#B5B1C7")
            outlineVariant = Color.parseColor("#38364A")
        }
    }

    private fun safeColor(context: Context, resId: Int, fallbackHex: String): Int =
        try {
            context.getColor(resId)
        } catch (_: Throwable) {
            Color.parseColor(fallbackHex)
        }

    fun dp(value: Int): Int = (value * density).toInt()
    fun dpf(value: Float): Float = value * density

    fun shape(
        fillColor: Int,
        radiusDp: Float,
        strokeColor: Int? = null,
        strokeDp: Float = 1f
    ): GradientDrawable = GradientDrawable().apply {
        setColor(fillColor)
        cornerRadius = dpf(radiusDp)
        if (strokeColor != null) {
            setStroke(dpf(strokeDp).toInt().coerceAtLeast(1), strokeColor)
        }
    }

    fun rippleShape(
        fillColor: Int,
        radiusDp: Float,
        rippleColor: Int = Color.argb(48, 255, 255, 255),
        strokeColor: Int? = null
    ): RippleDrawable = RippleDrawable(
        ColorStateList.valueOf(rippleColor),
        shape(fillColor, radiusDp, strokeColor),
        shape(Color.WHITE, radiusDp)
    )

    fun makeCard(
        context: Context,
        bgColor: Int = surfaceContainer,
        radiusDp: Float = 26f,
        padH: Int = 20,
        padV: Int = 18
    ): LinearLayout = LinearLayout(context).apply {
        orientation = LinearLayout.VERTICAL
        background = shape(bgColor, radiusDp)
        setPadding(dp(padH), dp(padV), dp(padH), dp(padV))
    }

    fun makePillButton(
        context: Context,
        label: String,
        bgColor: Int = primary,
        textColor: Int = onPrimary,
        padH: Int = 20,
        padV: Int = 11,
        textSp: Float = 13f,
        onClick: () -> Unit
    ): TextView = TextView(context).apply {
        text = label
        textSize = textSp
        setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
        setTextColor(textColor)
        gravity = Gravity.CENTER
        background = rippleShape(bgColor, 999f)
        setPadding(dp(padH), dp(padV), dp(padH), dp(padV))
        isClickable = true
        setOnClickListener { onClick() }
    }

    fun makeSectionTitle(context: Context, title: String): TextView = TextView(context).apply {
        text = title
        textSize = 14f
        setTypeface(Typeface.SANS_SERIF, Typeface.BOLD)
        setTextColor(primary)
        letterSpacing = 0.04f
        setPadding(dp(4), dp(14), dp(4), dp(10))
    }

    fun makeSegmentedToggle(
        context: Context,
        options: List<Pair<String, Boolean>>,
        onSelect: (Int) -> Unit
    ): LinearLayout {
        val group = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            background = shape(surfaceContainerHigh, 999f)
            setPadding(dp(4), dp(4), dp(4), dp(4))
        }
        options.forEachIndexed { idx, (label, selected) ->
            val btn = TextView(context).apply {
                text = label
                textSize = 13f
                setTypeface(Typeface.SANS_SERIF, if (selected) Typeface.BOLD else Typeface.NORMAL)
                setTextColor(if (selected) onPrimaryContainer else onSurfaceVariant)
                gravity = Gravity.CENTER
                background = if (selected) rippleShape(primaryContainer, 999f) else rippleShape(Color.TRANSPARENT, 999f)
                setPadding(dp(12), dp(10), dp(12), dp(10))
                setOnClickListener { onSelect(idx) }
            }
            group.addView(btn, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        }
        return group
    }

    fun makeDivider(context: Context): View = View(context).apply {
        setBackgroundColor(outlineVariant)
        layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1)).apply {
            topMargin = dp(12)
            bottomMargin = dp(12)
        }
    }
}
