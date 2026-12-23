package com.tucavr.controls

import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView
import com.tucavr.VRControlsPresentation
import com.tucavr.designsystem.VoidTheme

internal class ControlsTimelineRow(
    val view: LinearLayout,
    val timeLabel: TextView,
    val scrubTooltip: TextView,
    val seekBar: SeekBar,
    val totalTimeLabel: TextView,
)

internal fun createControlsTimelineRow(
    uiContext: Context,
    seekBarListener: SeekBar.OnSeekBarChangeListener,
): ControlsTimelineRow {
    val timelineRow =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            clipChildren = false
            clipToPadding = false
            layoutParams =
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    bottomMargin = VoidTheme.dpToPx(uiContext, 12f)
                }
        }

    val timeLabel =
        TextView(uiContext).apply {
            text = "00:00"
            typeface = VoidTheme.typefaceMono
            textSize = 20f
            setTextColor(VoidTheme.colorText)
        }
    timelineRow.addView(timeLabel)

    val seekBarContainer =
        FrameLayout(uiContext).apply {
            layoutParams =
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f).apply {
                    setMargins(VoidTheme.dpToPx(uiContext, 16f), 0, VoidTheme.dpToPx(uiContext, 16f), 0)
                }
            clipChildren = false
            clipToPadding = false
        }

    val scrubTooltip =
        TextView(uiContext).apply {
            typeface = VoidTheme.typefaceMono
            textSize = 20f
            setTextColor(VoidTheme.colorText)
            gravity = Gravity.CENTER
            val padH = VoidTheme.dpToPx(uiContext, 10f)
            val padV = VoidTheme.dpToPx(uiContext, 4f)
            setPadding(padH, padV, padH, padV)
            background =
                GradientDrawable().apply {
                    setColor(VoidTheme.colorSurfaceAlt)
                    cornerRadius = VoidTheme.dp(uiContext, 6f)
                    setStroke(VoidTheme.dpToPx(uiContext, 1.5f), VoidTheme.colorAccent)
                }
            visibility = View.GONE
            layoutParams =
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    Gravity.TOP or Gravity.START,
                )
            translationY = -VoidTheme.dpToPx(uiContext, 38f).toFloat()
        }
    seekBarContainer.addView(scrubTooltip)

    val seekBar =
        SeekBar(uiContext).apply {
            layoutParams =
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    Gravity.CENTER_VERTICAL,
                )
            progressTintList = android.content.res.ColorStateList.valueOf(VoidTheme.colorAccent)
            thumbTintList = android.content.res.ColorStateList.valueOf(VoidTheme.colorAccent)
            max = VRControlsPresentation.SEEK_BAR_MAX
            progress = 0
            setOnSeekBarChangeListener(seekBarListener)
        }
    seekBarContainer.addView(seekBar)
    timelineRow.addView(seekBarContainer)

    val totalTimeLabel =
        TextView(uiContext).apply {
            text = "00:00"
            typeface = VoidTheme.typefaceMono
            textSize = 20f
            setTextColor(VoidTheme.colorText)
        }
    timelineRow.addView(totalTimeLabel)

    return ControlsTimelineRow(
        view = timelineRow,
        timeLabel = timeLabel,
        scrubTooltip = scrubTooltip,
        seekBar = seekBar,
        totalTimeLabel = totalTimeLabel,
    )
}
