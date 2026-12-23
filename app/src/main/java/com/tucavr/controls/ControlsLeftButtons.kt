package com.tucavr.controls

import android.content.Context
import android.view.Gravity
import android.view.View
import android.widget.LinearLayout
import com.tucavr.BuildConfig
import com.tucavr.ControlsMenuType
import com.tucavr.R
import com.tucavr.VRControlsPresentation
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidIconButton
import com.tucavr.designsystem.VoidTheme

internal class ControlsLeftButtons(
    val view: LinearLayout,
    val btnFormat: VoidIconButton,
    val btnScreen: VoidIconButton,
    val btnEnvironment: VoidIconButton,
    val btnSecondScreen: VoidIconButton,
    val btnQueue: VoidIconButton,
)

internal fun createControlsLeftButtons(
    uiContext: Context,
    isPlaylistActive: Boolean,
    onToggleMenu: (ControlsMenuType) -> Unit,
    onSecondScreen: () -> Unit,
): ControlsLeftButtons {
    val secondaryIconPx = VoidTheme.dpToPx(uiContext, VRControlsPresentation.MIN_INTERACTIVE_BUTTON_DP)

    // Left Group: 3D format, Screen, Environment, Queue
    val leftGroup =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

    val btnFormat =
        VoidIconButton(
            uiContext,
            R.drawable.icon_3d_sbs,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            minimumWidth = secondaryIconPx
            minimumHeight = secondaryIconPx
            layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
            contentDescription = uiContext.getString(R.string.player_btn_format)
            setOnClickListener { onToggleMenu(ControlsMenuType.FORMAT_3D) }
        }
    leftGroup.addView(btnFormat)

    val btnScreen =
        VoidIconButton(
            uiContext,
            R.drawable.icon_2d,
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
            contentDescription = uiContext.getString(R.string.player_btn_screen)
            setOnClickListener { onToggleMenu(ControlsMenuType.SCREEN) }
        }
    leftGroup.addView(btnScreen)

    val btnEnvironment =
        VoidIconButton(
            uiContext,
            R.drawable.icon_environment,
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
            contentDescription = uiContext.getString(R.string.player_btn_environment)
            setOnClickListener { onToggleMenu(ControlsMenuType.ENVIRONMENT) }
        }
    leftGroup.addView(btnEnvironment)

    val btnSecondScreen =
        VoidIconButton(
            uiContext,
            R.drawable.icon_second_screen,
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
            // The GLES fallback build has no second screen.
            visibility = if (BuildConfig.GRAPHICS_API == "VULKAN") View.VISIBLE else View.GONE
            setOnClickListener { onSecondScreen() }
        }
    leftGroup.addView(btnSecondScreen)

    val btnQueue =
        VoidIconButton(
            uiContext,
            R.drawable.ic_view_list,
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
            contentDescription = uiContext.getString(R.string.player_btn_playlist)
            visibility = if (isPlaylistActive) View.VISIBLE else View.GONE
            setOnClickListener { onToggleMenu(ControlsMenuType.PLAYLIST) }
        }
    leftGroup.addView(btnQueue)

    return ControlsLeftButtons(
        view = leftGroup,
        btnFormat = btnFormat,
        btnScreen = btnScreen,
        btnEnvironment = btnEnvironment,
        btnSecondScreen = btnSecondScreen,
        btnQueue = btnQueue,
    )
}
