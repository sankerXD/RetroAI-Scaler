package com.retroai.scaler.ui

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RadialGradient
import android.graphics.Shader
import android.util.AttributeSet
import android.view.View
import android.view.animation.LinearInterpolator

/**
 * The running/stopped state, as the largest thing on the screen.
 *
 * The main screen used to say this in a twelve-pixel dot beside a line of text,
 * and once everything is granted and configured that line is the only thing on
 * the screen with anything to report - the rest is a column of cards saying
 * "done". So a screen whose whole job at that moment is to tell you the engine
 * is alive was spending a third of its height on nothing.
 *
 * Two rings expanding outward and fading, plus a soft core. It is deliberately
 * slow: this is an at-rest state, not a progress indicator, and something that
 * ticks quickly at the centre of a screen reads as waiting for you.
 */
class StatusPulseView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyle: Int = 0
) : View(context, attrs, defStyle) {

    private val corePaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val glowPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
    }

    private var phase = 0f
    private var animator: ValueAnimator? = null

    /** Accent while running, muted while stopped. */
    var active: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            if (value) start() else stop()
            invalidate()
        }

    private var tint: Int = Color.parseColor("#00E676")
    private var idleTint: Int = Color.parseColor("#3A4557")

    private fun start() {
        if (animator != null) return
        animator = ValueAnimator.ofFloat(0f, 1f).apply {
            duration = 2600L
            repeatCount = ValueAnimator.INFINITE
            interpolator = LinearInterpolator()
            addUpdateListener {
                phase = it.animatedValue as Float
                invalidate()
            }
            start()
        }
    }

    private fun stop() {
        animator?.cancel()
        animator = null
        phase = 0f
    }

    /**
     * The animation is tied to the window, not to the Activity's lifecycle.
     *
     * An infinite ValueAnimator left running behind a stopped Activity keeps
     * the process drawing forever - a battery drain nothing on screen would
     * ever explain. Detaching is the one event that always happens.
     */
    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (active) start()
    }

    override fun onDetachedFromWindow() {
        stop()
        super.onDetachedFromWindow()
    }

    override fun onVisibilityAggregated(isVisible: Boolean) {
        super.onVisibilityAggregated(isVisible)
        if (isVisible && active) start() else if (!isVisible) stop()
    }

    override fun onDraw(canvas: Canvas) {
        val cx = width * 0.5f
        val cy = height * 0.5f
        val maxR = minOf(cx, cy)
        if (maxR <= 0f) return

        val colour = if (active) tint else idleTint

        // A soft bloom under everything, so the rings emerge from something
        // rather than floating on the flat panel background.
        glowPaint.shader = RadialGradient(
            cx, cy, maxR,
            intArrayOf(
                (colour and 0x00FFFFFF) or (if (active) 0x38000000 else 0x18000000),
                colour and 0x00FFFFFF
            ),
            floatArrayOf(0f, 1f),
            Shader.TileMode.CLAMP
        )
        canvas.drawCircle(cx, cy, maxR, glowPaint)

        if (active) {
            // Two rings, half a cycle apart, so there is always one on screen
            // and the sequence never reads as a single repeating blink.
            for (i in 0..1) {
                val t = (phase + i * 0.5f) % 1f
                val r = maxR * (0.44f + 0.54f * t)
                val alpha = ((1f - t) * (1f - t) * 150f).toInt().coerceIn(0, 255)
                ringPaint.color = (colour and 0x00FFFFFF) or (alpha shl 24)
                ringPaint.strokeWidth = maxR * 0.045f * (1f - 0.5f * t)
                canvas.drawCircle(cx, cy, r, ringPaint)
            }
        }

        // The core holds still. It is the state; the rings are only its pulse.
        corePaint.color = colour
        canvas.drawCircle(cx, cy, maxR * 0.27f, corePaint)
        ringPaint.color = (colour and 0x00FFFFFF) or 0x66000000.toInt()
        ringPaint.strokeWidth = maxR * 0.03f
        canvas.drawCircle(cx, cy, maxR * 0.42f, ringPaint)
    }
}
