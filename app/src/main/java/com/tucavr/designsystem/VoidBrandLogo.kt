package com.tucavr.designsystem

import android.content.Context
import android.widget.ImageView
import android.widget.LinearLayout
import com.tucavr.R
import kotlin.math.roundToInt

/**
 * Brand logo views backed by vector drawables generated from design/logo/scene.py.
 * Computes explicit width from height and canonical aspect ratio so nested LinearLayouts
 * on the VR VirtualDisplay measure deterministically without adjustViewBounds quirks.
 */
object VoidBrandLogo {
    const val LOCKUP_VIEWPORT_WIDTH = 680f
    const val LOCKUP_VIEWPORT_HEIGHT = 228f
    const val LOCKUP_ASPECT_RATIO = LOCKUP_VIEWPORT_WIDTH / LOCKUP_VIEWPORT_HEIGHT

    fun lockupWidthPx(heightPx: Int): Int = (heightPx * LOCKUP_ASPECT_RATIO).roundToInt()

    fun lockup(
        context: Context,
        heightDp: Float = 48f,
    ): ImageView {
        val heightPx = VoidTheme.dpToPx(context, heightDp)
        val widthPx = lockupWidthPx(heightPx)
        return ImageView(context).apply {
            setImageResource(R.drawable.brand_logo_lockup)
            scaleType = ImageView.ScaleType.FIT_CENTER
            contentDescription = context.getString(R.string.app_name)
            layoutParams = LinearLayout.LayoutParams(widthPx, heightPx)
        }
    }

    fun symbol(
        context: Context,
        sizeDp: Float = 40f,
    ): ImageView {
        val sizePx = VoidTheme.dpToPx(context, sizeDp)
        return ImageView(context).apply {
            setImageResource(R.drawable.brand_symbol)
            scaleType = ImageView.ScaleType.FIT_CENTER
            contentDescription = context.getString(R.string.app_name)
            layoutParams = LinearLayout.LayoutParams(sizePx, sizePx)
        }
    }
}
