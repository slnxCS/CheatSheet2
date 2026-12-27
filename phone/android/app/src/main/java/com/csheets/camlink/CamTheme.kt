package com.csheets.camlink

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.graphics.drawable.StateListDrawable
import android.view.Gravity
import android.widget.Button
import android.widget.TextView

internal object CamTheme {
    val page = Color.rgb(16, 21, 25)
    val panel = Color.rgb(25, 34, 37)
    val raised = Color.rgb(34, 47, 50)
    val line = Color.rgb(57, 73, 75)
    val text = Color.rgb(236, 245, 241)
    val muted = Color.rgb(178, 196, 191)
    val accent = Color.rgb(168, 243, 210)
    val ink = Color.rgb(16, 42, 33)
    val warning = Color.rgb(247, 205, 151)
}

internal fun Context.dp(value: Int): Int =
    (value * resources.displayMetrics.density + .5f).toInt()

internal fun Context.surface(color: Int, radius: Int, border: Int? = null) =
    GradientDrawable().apply {
        setColor(color)
        cornerRadius = dp(radius).toFloat()
        if (border != null) setStroke(dp(1), border)
    }

internal fun TextView.heading(size: Float) {
    textSize = size
    setTextColor(CamTheme.text)
    typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
}

internal fun Context.action(label: String, primary: Boolean = false, click: () -> Unit): Button =
    Button(this).apply {
        text = label
        isAllCaps = false
        textSize = 13f
        minWidth = 0
        minHeight = dp(48)
        gravity = Gravity.CENTER
        setPadding(dp(12), dp(2), dp(12), dp(2))
        val disabled = -android.R.attr.state_enabled
        setTextColor(ColorStateList(
            arrayOf(intArrayOf(disabled), intArrayOf()),
            intArrayOf(CamTheme.muted, if (primary) CamTheme.ink else CamTheme.text)
        ))
        background = StateListDrawable().apply {
            addState(intArrayOf(disabled), surface(CamTheme.panel, 14, CamTheme.line))
            addState(intArrayOf(), RippleDrawable(
                ColorStateList.valueOf(0x28FFFFFF),
                surface(if (primary) CamTheme.accent else CamTheme.raised, 14),
                null
            ))
        }
        setOnClickListener { click() }
    }
