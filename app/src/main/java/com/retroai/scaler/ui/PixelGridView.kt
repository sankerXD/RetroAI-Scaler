package com.retroai.scaler.ui

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.util.AttributeSet
import android.view.View
import androidx.core.content.ContextCompat
import com.retroai.scaler.R
import kotlin.math.roundToInt

/**
 * The grid paper the whole screen is drawn on.
 *
 * This is a view rather than a drawable because the grid has to be a real
 * measurement - one line every [R.dimen.px_grid] - and the only way to tile a
 * pattern from a drawable resource is a bitmap, which is fixed in *pixels*.
 * A 16px tile is 16dp on a mdpi phone and 4dp on the handheld this ships on,
 * which is not a coarser or finer version of the same design, it is graph
 * paper turning into a grey wash.
 *
 * Drawn as lines rather than as a shader for the same reason the edge band is
 * drawn as strokes: a BitmapShader would need that bitmap, and at a couple of
 * hundred drawLine calls on a static background this costs nothing.
 *
 * DELIBERATELY BEHIND EVERYTHING. It takes no touches and reports no state;
 * it is the page, and the page is not a control.
 */
class PixelGridView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyle: Int = 0
) : View(context, attrs, defStyle) {

    private val paint = Paint().apply {
        // No antialiasing anywhere in this design, and here it would actively
        // hurt: a 1px line landing between two device pixels gets smeared
        // across both at half strength, which on a #f1ece5 line against a
        // #fffefb ground is the difference between a grid and nothing.
        isAntiAlias = false
        style = Paint.Style.STROKE
        color = ContextCompat.getColor(context, R.color.px_grid)
    }

    private val pitch = resources.getDimension(R.dimen.px_grid)

    init {
        isClickable = false
        isFocusable = false
        setWillNotDraw(false)
        setBackgroundColor(ContextCompat.getColor(context, R.color.px_canvas))
    }

    override fun onDraw(canvas: Canvas) {
        if (pitch < 1f) return

        // Snapped to whole pixels. A grid whose lines land on fractional
        // coordinates renders at inconsistent weights across the screen - some
        // lines crisp, some half-lit - which reads as a rendering fault rather
        // than as paper.
        paint.strokeWidth = 1f

        val w = width.toFloat()
        val h = height.toFloat()

        var x = pitch
        while (x < w) {
            val px = x.roundToInt().toFloat() + 0.5f
            canvas.drawLine(px, 0f, px, h, paint)
            x += pitch
        }
        var y = pitch
        while (y < h) {
            val py = y.roundToInt().toFloat() + 0.5f
            canvas.drawLine(0f, py, w, py, paint)
            y += pitch
        }
    }
}
