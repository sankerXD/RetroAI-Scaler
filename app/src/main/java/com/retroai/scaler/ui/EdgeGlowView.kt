package com.retroai.scaler.ui

import android.animation.Animator
import android.animation.AnimatorListenerAdapter
import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Canvas
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.SweepGradient
import android.util.AttributeSet
import android.view.View
import android.view.animation.AccelerateDecelerateInterpolator
import android.view.animation.DecelerateInterpolator

/**
 * A band of light running round the edge of the screen when the engine starts
 * or stops.
 *
 * It is the only feedback either action gets. Both take a moment to happen -
 * starting goes through a service bind and a pipeline bring-up, stopping tears
 * one down - and before this the screen simply sat there until a label
 * changed, which reads as a button that did nothing.
 *
 * DRAWN AS CONCENTRIC STROKES, NOT AS A BLUR. The obvious way to get a glow is
 * a BlurMaskFilter, and it is not supported on a hardware-accelerated canvas:
 * it forces the whole view into a software layer, which at 1280x960 is a
 * full-screen bitmap re-uploaded every frame for the length of the animation.
 * Six strokes from wide-and-faint to narrow-and-bright cost nothing and are
 * indistinguishable once they overlap.
 */
class EdgeGlowView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyle: Int = 0
) : View(context, attrs, defStyle) {

    enum class Mode { START, STOP }

    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val rect = RectF()
    private val matrix = Matrix()

    private var animator: ValueAnimator? = null
    private var mode = Mode.START
    private var progress = 0f
    private var angle = 0f
    private var intensity = 0f

    /**
     * Starting: the full spectrum, turning. Stopping: one cool colour that
     * drains to grey.
     *
     * The two have to be told apart at a glance and without reading anything,
     * so they differ in the dimension the eye picks up first - colour - rather
     * than in speed or direction, which need something to compare against
     * before they mean anything.
     */
    private val startColours = intArrayOf(
        0xFF00E5FF.toInt(), 0xFF7C4DFF.toInt(), 0xFFFF4D9D.toInt(),
        0xFFFF9100.toInt(), 0xFF00E676.toInt(), 0xFF00E5FF.toInt()
    )
    private val stopColours = intArrayOf(
        0xFF7FD8E8.toInt(), 0xFF4A5A6E.toInt(), 0xFF7FD8E8.toInt(),
        0xFF4A5A6E.toInt(), 0xFF7FD8E8.toInt()
    )

    init {
        // Decoration only: it covers the whole screen, so anything it consumed
        // would be a control the player could not reach.
        isClickable = false
        isFocusable = false
        visibility = GONE
    }

    fun play(mode: Mode) {
        this.mode = mode
        animator?.cancel()
        visibility = VISIBLE
        animator = ValueAnimator.ofFloat(0f, 1f).apply {
            // Long enough to be watched rather than glimpsed. The first pass
            // ran in 1.5s and read as a flash - by the time the eye found it,
            // it was fading. These carry roughly two full turns at a speed you
            // can actually follow round the edge.
            duration = if (mode == Mode.START) 3200L else 2400L
            interpolator = if (mode == Mode.START) AccelerateDecelerateInterpolator()
                           else DecelerateInterpolator(1.8f)
            addUpdateListener {
                progress = it.animatedValue as Float
                // Rising fast, holding, then leaving slowly. The hold is what
                // the extra duration buys: a band that starts fading the
                // instant it arrives is a flash however long you make it.
                intensity = when {
                    progress < 0.10f -> progress / 0.10f
                    progress < 0.55f -> 1f
                    else -> 1f - ((progress - 0.55f) / 0.45f)
                }
                angle = if (mode == Mode.START) progress * 720f
                        // Decelerating to a halt - a flywheel losing its drive,
                        // which is the shape of a thing being switched off.
                        else progress * 300f
                invalidate()
            }
            addListener(object : AnimatorListenerAdapter() {
                override fun onAnimationEnd(animation: Animator) {
                    visibility = GONE
                    animator = null
                }
            })
            start()
        }
    }

    override fun onDetachedFromWindow() {
        animator?.cancel()
        animator = null
        super.onDetachedFromWindow()
    }

    override fun onDraw(canvas: Canvas) {
        if (intensity <= 0.001f) return

        val w = width.toFloat()
        val h = height.toFloat()
        // Follows the display's own rounded corners rather than sitting inside
        // a square: on a handheld the band is read against the bezel, and a
        // square light on a rounded screen looks like a mistake.
        val radius = resources.displayMetrics.density * 26f
        val colours = if (mode == Mode.START) startColours else stopColours

        val sweep = SweepGradient(w * 0.5f, h * 0.5f, colours, null)
        matrix.setRotate(angle, w * 0.5f, h * 0.5f)
        sweep.setLocalMatrix(matrix)
        paint.shader = sweep

        // Stopping drains the colour as it goes, so the last thing on screen is
        // grey rather than a colour that simply got dimmer.
        val drain = if (mode == Mode.STOP) 1f - 0.55f * progress else 1f

        val density = resources.displayMetrics.density
        for (i in 5 downTo 0) {
            val spread = i / 5f                       // 1 = outermost and faintest
            val strokePx = density * (2.5f + 16f * spread)
            val alpha = (intensity * drain * (1f - spread * 0.82f) * 235f).toInt()
            if (alpha <= 1) continue
            paint.alpha = alpha
            paint.strokeWidth = strokePx
            val inset = strokePx * 0.5f
            rect.set(inset, inset, w - inset, h - inset)
            canvas.drawRoundRect(rect, radius, radius, paint)
        }
        paint.alpha = 255
    }
}
