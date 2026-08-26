package com.retroai.scaler.ui

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.util.AttributeSet
import android.view.View
import androidx.core.content.ContextCompat
import com.retroai.scaler.R
import kotlin.math.floor

/**
 * The running/stopped state, as a lamp.
 *
 * Was two antialiased rings expanding out of a radial bloom. Every part of
 * that is a thing this design does not have: no circles, no gradients, no
 * partial alpha, and no motion that lands between frames.
 *
 * What replaces it is design.md §6's own spec - a square halo stepping outward
 * in six discrete frames, 1.6s a cycle. The stepping is the point. A smoothly
 * expanding ring is a continuous quantity being displayed continuously; six
 * positions with hard jumps between them is a counter, and a counter is what
 * a piece of 8-bit hardware would have had.
 *
 * The lamp itself never moves or fades. It is the state; the halo is only its
 * pulse, and on the stopped screen there is no halo at all - a lamp that
 * keeps breathing while the engine is off is a lamp reporting the wrong thing.
 */
class StatusPulseView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyle: Int = 0
) : View(context, attrs, defStyle) {

    private val fill = Paint().apply { isAntiAlias = false }
    private val stroke = Paint().apply {
        isAntiAlias = false
        style = Paint.Style.STROKE
    }

    private val accent = ContextCompat.getColor(context, R.color.px_primary)
    private val ink = ContextCompat.getColor(context, R.color.px_ink)
    private val mute = ContextCompat.getColor(context, R.color.px_mute)
    private val idleEdge = ContextCompat.getColor(context, R.color.px_body)

    private val border = resources.getDimension(R.dimen.px_stroke_icon)

    /** Which of the six halo frames is showing. Never a fraction. */
    private var frame = 0
    private var animator: ValueAnimator? = null

    /** Accent while running, mute while stopped. */
    var active: Boolean = false
        set(value) {
            if (field == value) return
            field = value
            if (value) start() else stop()
            invalidate()
        }

    private fun start() {
        if (animator != null) return
        animator = ValueAnimator.ofFloat(0f, FRAMES.toFloat()).apply {
            duration = 1600L
            repeatCount = ValueAnimator.INFINITE
            // No interpolator worth naming: the value is floored to a frame
            // index on the way out, so easing it would only change how long
            // each of the six frames is held, not how it moves between them.
            interpolator = android.view.animation.LinearInterpolator()
            addUpdateListener {
                val next = floor(it.animatedValue as Float).toInt().coerceIn(0, FRAMES - 1)
                if (next != frame) {
                    frame = next
                    invalidate()
                }
            }
            start()
        }
    }

    private fun stop() {
        animator?.cancel()
        animator = null
        frame = 0
    }

    /**
     * Tied to the window, not to the Activity's lifecycle. An infinite
     * ValueAnimator left running behind a stopped Activity keeps the process
     * drawing forever - a battery drain nothing on screen would ever explain.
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
        val w = width.toFloat()
        val h = height.toFloat()
        val side = minOf(w, h)
        if (side <= 0f) return

        val cx = w * 0.5f
        val cy = h * 0.5f

        // The view's box is BIGGER than the lamp. The halo steps outward and
        // the view clips, so the difference between the two is exactly how far
        // the pulse gets to travel - at the mock's own 28dp with the lamp
        // filling it there is nowhere for it to go, and the first frame is
        // already at the edge.
        val core = side * 0.58f
        val reach = (side * 0.5f) - (core * 0.5f)

        if (active) {
            // One square per frame, each further out and thinner than the
            // last. Alpha steps with it - six values, not a ramp - because a
            // continuously fading edge is the same sub-frame smoothness the
            // stepping exists to remove.
            val t = frame / FRAMES.toFloat()
            val half = core * 0.5f + reach * t
            val alpha = ((1f - t) * 200f).toInt().coerceIn(0, 255)
            if (alpha > 0) {
                stroke.color = (accent and 0x00FFFFFF) or (alpha shl 24)
                stroke.strokeWidth = border
                val inset = border * 0.5f
                canvas.drawRect(
                    cx - half + inset, cy - half + inset,
                    cx + half - inset, cy + half - inset,
                    stroke
                )
            }
        }

        val half = core * 0.5f
        fill.color = if (active) accent else mute
        canvas.drawRect(cx - half, cy - half, cx + half, cy + half, fill)

        stroke.color = if (active) ink else idleEdge
        stroke.strokeWidth = border
        val inset = border * 0.5f
        canvas.drawRect(
            cx - half + inset, cy - half + inset,
            cx + half - inset, cy + half - inset,
            stroke
        )
    }

    private companion object {
        const val FRAMES = 6
    }
}
