package com.retroai.scaler.ui

import android.animation.Animator
import android.animation.AnimatorListenerAdapter
import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.util.AttributeSet
import android.view.View
import android.view.animation.LinearInterpolator
import com.retroai.scaler.R
import kotlin.math.floor
import kotlin.math.roundToInt

/**
 * The marquee border: hard-edged blocks chasing round the edge of the screen
 * when the engine starts or stops.
 *
 * It is the only feedback either action gets. Both take a moment to happen -
 * starting goes through a service bind and a pipeline bring-up, stopping tears
 * one down - and before this the screen simply sat there until a label
 * changed, which reads as a button that did nothing.
 *
 * WHAT CHANGED. This used to be six concentric antialiased strokes filled with
 * a rotating SweepGradient, following the display's rounded corners. Every
 * part of that is now wrong: the design has no gradients, no soft edges, no
 * partial alpha outside a fixed ramp, and no rounded anything. What is here
 * instead is design.md 1a, drawn directly - four independent bands of 16dp
 * blocks, cycling through eight colours, chasing top -> right -> bottom ->
 * left so the motion joins up into one loop round the frame.
 *
 * The four bands run the full length of their edge and paint in that order, so
 * the corners belong to whichever band is drawn last. That is the same overlap
 * the mock has and it is invisible: at a corner both bands are the same colour
 * ramp at nearly the same phase.
 *
 * Still no BlurMaskFilter, for the reason the old comment gave: it is not
 * supported on a hardware-accelerated canvas and forces the whole view into a
 * software layer, which at 1280x960 is a full-screen bitmap re-uploaded every
 * frame. This version draws a few dozen filled rectangles and needs no layer
 * at all.
 */
class EdgeGlowView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyle: Int = 0
) : View(context, attrs, defStyle) {

    enum class Mode { START, STOP }

    private val paint = Paint().apply { isAntiAlias = false }

    private var animator: ValueAnimator? = null
    private var mode = Mode.START
    private var progress = 0f
    private var offset = 0f
    private var alpha255 = 0

    /**
     * Starting: the full spectrum, turning. Stopping: the palette's own
     * luminance ramp, ink through cream to the accent, which drains rather
     * than spins.
     *
     * The two have to be told apart at a glance and without reading anything,
     * so they differ in the dimension the eye picks up first - colour - rather
     * than in speed or direction, which need something to compare against
     * before they mean anything.
     *
     * The eight starting colours are the one place in this app that leaves the
     * palette, and design.md §8.1 flags it as a deliberate exception: the
     * rainbow chase is the animation the app is recognised by, and the whole
     * point of a border that appears for three seconds and leaves is that it
     * is not competing with anything for the accent.
     */
    private val startColours = intArrayOf(
        0xFFFF4F00.toInt(), 0xFFFF8A00.toInt(), 0xFFF2C200.toInt(), 0xFF5FA86A.toInt(),
        0xFF2F9C95.toInt(), 0xFF4A6FD4.toInt(), 0xFF8D5BA6.toInt(), 0xFFD94F8A.toInt()
    )
    private val stopColours = intArrayOf(
        0xFF201515.toInt(), 0xFF3D302A.toInt(), 0xFF605D52.toInt(), 0xFF939084.toInt(),
        0xFFC5C0B1.toInt(), 0xFFF8F4F0.toInt(), 0xFFFFB08A.toInt(), 0xFFFF4F00.toInt()
    )

    private val band = resources.getDimension(R.dimen.px_marquee)
    /** One block. Sized off the band so the run reads as square tiles. */
    private val block = band * 1.4f
    private val period get() = block * startColours.size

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
            // it was fading.
            duration = if (mode == Mode.START) 3200L else 2400L
            // Linear, and the same both ways. design.md 1a specifies a constant
            // 3s-per-lap chase; an eased marquee is a marquee that slows down
            // in the middle for no stated reason.
            interpolator = LinearInterpolator()
            addUpdateListener {
                progress = it.animatedValue as Float

                // Stopping decelerates to a halt - a flywheel losing its drive,
                // which is the shape of a thing being switched off. Starting
                // runs at a flat speed for the whole three seconds.
                val travel = if (mode == Mode.START) progress
                             else 1f - (1f - progress) * (1f - progress)
                offset = travel * period * LAPS

                // Quantised to the design's dither ramp - 0/25/50/75/100 - so
                // the band arrives and leaves in whole steps. §4 rules out
                // partial alpha outright, and a continuous fade is the one
                // effect that would have survived the rewrite unexamined
                // simply because it is what the old version did.
                val envelope = when {
                    progress < 0.10f -> progress / 0.10f
                    progress < 0.55f -> 1f
                    else -> 1f - ((progress - 0.55f) / 0.45f)
                }
                alpha255 = ((floor(envelope * 4f).coerceIn(0f, 4f)) / 4f * 255f).toInt()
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
        if (alpha255 <= 0) return

        val w = width.toFloat()
        val h = height.toFloat()
        val colours = if (mode == Mode.START) startColours else stopColours

        // Top runs right, right runs down, bottom runs left, left runs up:
        // laid end to end that is one continuous circuit clockwise, which is
        // what makes four independent scrolling strips read as a single thing
        // going round rather than as four things going in four directions.
        drawBand(canvas, colours, 0f, 0f, w, band, horizontal = true, forward = true)
        drawBand(canvas, colours, w - band, 0f, band, h, horizontal = false, forward = true)
        drawBand(canvas, colours, 0f, h - band, w, band, horizontal = true, forward = false)
        drawBand(canvas, colours, 0f, 0f, band, h, horizontal = false, forward = false)
    }

    private fun drawBand(
        canvas: Canvas,
        colours: IntArray,
        x: Float,
        y: Float,
        w: Float,
        h: Float,
        horizontal: Boolean,
        forward: Boolean
    ) {
        val span = if (horizontal) w else h
        val shift = offset % period
        val phase = if (forward) shift else period - shift

        val save = canvas.save()
        canvas.clipRect(x, y, x + w, y + h)

        var i = 0
        var p = -phase
        while (p < span) {
            paint.color = colours[i % colours.size]
            paint.alpha = alpha255
            // Rounded to whole pixels. The blocks are the design's hard edge;
            // letting them land on fractional coordinates hands that edge back
            // to the rasteriser, which softens it across two pixel columns.
            val a = p.roundToInt().toFloat()
            val b = (p + block).roundToInt().toFloat()
            if (horizontal) {
                canvas.drawRect(x + a, y, x + b, y + h, paint)
            } else {
                canvas.drawRect(x, y + a, x + w, y + b, paint)
            }
            p += block
            i++
        }

        canvas.restoreToCount(save)
    }

    private companion object {
        /** Laps of the eight-colour cycle over the animation's full run. */
        const val LAPS = 6f
    }
}
