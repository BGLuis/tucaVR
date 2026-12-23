package com.tucavr.controls

import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView
import com.tucavr.ControlsMenuType
import com.tucavr.R
import com.tucavr.VRControlsPresentation
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidIconButton
import com.tucavr.designsystem.VoidTheme

internal class ControlsRightButtons(
    val view: LinearLayout,
    val btnSubtitles: VoidIconButton,
    val btnAudio: VoidIconButton,
    val btnSpeed: TextView,
    val btnVolume: VoidIconButton,
    val btnDebugStats: VoidIconButton,
)

internal fun createControlsRightButtons(
    uiContext: Context,
    speedText: String,
    isDebugStatsEnabled: Boolean,
    onToggleMenu: (ControlsMenuType) -> Unit,
    onCycleDebugStats: () -> Unit,
): ControlsRightButtons {
    val secondaryIconPx = VoidTheme.dpToPx(uiContext, VRControlsPresentation.MIN_INTERACTIVE_BUTTON_DP)

    // Right Group: Subtitles, Audio, Speed, Volume, Stats
    val rightGroup =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

    val btnSubtitles =
        VoidIconButton(
            uiContext,
            R.drawable.icon_subtitles,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
            contentDescription = uiContext.getString(R.string.player_btn_subtitles)
            setOnClickListener { onToggleMenu(ControlsMenuType.SUBTITLES) }
        }
    rightGroup.addView(btnSubtitles)

    val btnAudio =
        VoidIconButton(
            uiContext,
            R.drawable.ic_audio,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams =
                LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                }
            contentDescription = uiContext.getString(R.string.player_btn_audio)
            setOnClickListener { onToggleMenu(ControlsMenuType.AUDIO) }
        }
    rightGroup.addView(btnAudio)

    val btnSpeed =
        TextView(uiContext).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams =
                LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                }
            gravity = Gravity.CENTER
            typeface = VoidTheme.typefaceMono
            textSize = 18f
            setTextColor(VoidTheme.colorText)
            text = speedText
            contentDescription = uiContext.getString(R.string.player_btn_speed)
            background =
                GradientDrawable().apply {
                    setColor(VoidTheme.colorSurface)
                    cornerRadius = VoidTheme.dp(uiContext, 36f)
                    setStroke(VoidTheme.dpToPx(uiContext, 1.5f), VoidTheme.colorBorder)
                }
            isClickable = true
            isFocusable = true
            setOnClickListener { onToggleMenu(ControlsMenuType.SPEED) }
        }
    rightGroup.addView(btnSpeed)

    val btnVolume =
        VoidIconButton(
            uiContext,
            R.drawable.icon_volume_2,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams =
                LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                }
            contentDescription = uiContext.getString(R.string.player_btn_volume)
            setOnClickListener { onToggleMenu(ControlsMenuType.VOLUME) }
        }
    rightGroup.addView(btnVolume)

    val btnDebugStats =
        VoidIconButton(
            uiContext,
            R.drawable.icon_stats,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams =
                LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                }
            contentDescription = uiContext.getString(R.string.player_btn_debug_stats)
            visibility = if (isDebugStatsEnabled) View.VISIBLE else View.GONE
            setOnClickListener { onCycleDebugStats() }
        }
    rightGroup.addView(btnDebugStats)

    return ControlsRightButtons(
        view = rightGroup,
        btnSubtitles = btnSubtitles,
        btnAudio = btnAudio,
        btnSpeed = btnSpeed,
        btnVolume = btnVolume,
        btnDebugStats = btnDebugStats,
    )
}
