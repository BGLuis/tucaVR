package com.tucavr.controls

import android.content.Context
import android.view.Gravity
import android.view.View
import android.widget.LinearLayout
import com.tucavr.R
import com.tucavr.VRControlsPresentation
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidIconButton
import com.tucavr.designsystem.VoidTheme

internal class ControlsCenterButtons(
    val view: LinearLayout,
    val btnPrevious: VoidIconButton,
    val btnPlayPause: VoidIconButton,
    val btnNext: VoidIconButton,
)

internal fun createControlsCenterButtons(
    uiContext: Context,
    isPlaylistActive: Boolean,
    onPrevious: () -> Unit,
    onRewind: () -> Unit,
    onPlayPause: () -> Unit,
    onForward: () -> Unit,
    onNext: () -> Unit,
): ControlsCenterButtons {
    val secondaryIconPx = VoidTheme.dpToPx(uiContext, VRControlsPresentation.MIN_INTERACTIVE_BUTTON_DP)
    val primaryButtonPx = VoidTheme.dpToPx(uiContext, VRControlsPresentation.PRIMARY_INTERACTIVE_BUTTON_DP)

    // Center Group: Previous, -10s, Play/Pause (96px), +10s, Next
    val centerGroup =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

    val btnPrevious =
        VoidIconButton(
            uiContext,
            R.drawable.icon_skip_back,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams =
                LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                    rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                }
            contentDescription = uiContext.getString(R.string.player_btn_previous)
            visibility = if (isPlaylistActive) View.VISIBLE else View.GONE
            setOnClickListener { onPrevious() }
        }
    centerGroup.addView(btnPrevious)

    val btnRewind =
        VoidIconButton(
            uiContext,
            R.drawable.icon_skip_back,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
            contentDescription = uiContext.getString(R.string.player_btn_rewind)
            setOnClickListener { onRewind() }
        }
    centerGroup.addView(btnRewind)

    val btnPlayPause =
        VoidIconButton(
            uiContext,
            R.drawable.icon_pause,
            VoidButtonStyle.PRIMARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = primaryButtonPx
            minimumHeight = primaryButtonPx
            layoutParams =
                LinearLayout.LayoutParams(primaryButtonPx, primaryButtonPx).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 16f)
                    rightMargin = VoidTheme.dpToPx(uiContext, 16f)
                }
            contentDescription = uiContext.getString(R.string.player_btn_play_pause)
            setOnClickListener { onPlayPause() }
        }
    centerGroup.addView(btnPlayPause)

    val btnForward =
        VoidIconButton(
            uiContext,
            R.drawable.icon_skip_forward,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
            contentDescription = uiContext.getString(R.string.player_btn_forward)
            setOnClickListener { onForward() }
        }
    centerGroup.addView(btnForward)

    val btnNext =
        VoidIconButton(
            uiContext,
            R.drawable.icon_skip_forward,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams =
                LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 8f)
                }
            contentDescription = uiContext.getString(R.string.player_btn_next)
            visibility = if (isPlaylistActive) View.VISIBLE else View.GONE
            setOnClickListener { onNext() }
        }
    centerGroup.addView(btnNext)

    return ControlsCenterButtons(
        view = centerGroup,
        btnPrevious = btnPrevious,
        btnPlayPause = btnPlayPause,
        btnNext = btnNext,
    )
}
