package com.tucavr.controls

import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import com.tucavr.R
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidIconButton
import com.tucavr.designsystem.VoidTheme

internal class ControlsTopRow(
    val view: LinearLayout,
    val titleLabel: TextView,
    val batteryIcon: ImageView,
    val batteryLabel: TextView,
    val clockLabel: TextView,
    val thermalIcon: ImageView,
    val thermalLabel: TextView,
    val qualityBadge: TextView,
)

internal fun createControlsTopRow(
    uiContext: Context,
    onStop: () -> Unit,
): ControlsTopRow {
    val topRow =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams =
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    bottomMargin = VoidTheme.dpToPx(uiContext, 8f)
                }
        }

    val btnClose =
        VoidIconButton(
            uiContext,
            R.drawable.icon_x,
            VoidButtonStyle.SECONDARY,
            isCircular = true,
            isTransparent = true,
        ).apply {
            val closeSize = VoidTheme.dpToPx(uiContext, 56f)
            minimumWidth = closeSize
            minimumHeight = closeSize
            layoutParams = LinearLayout.LayoutParams(closeSize, closeSize)
            contentDescription = uiContext.getString(R.string.player_btn_stop)
            setOnClickListener { onStop() }
        }
    topRow.addView(btnClose)

    val titleLabel =
        TextView(uiContext).apply {
            text = ""
            typeface = VoidTheme.typefaceTitle
            textSize = 22f
            setTextColor(VoidTheme.colorText)
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            gravity = Gravity.START or Gravity.CENTER_VERTICAL
            layoutParams =
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                    setMargins(VoidTheme.dpToPx(uiContext, 14f), 0, VoidTheme.dpToPx(uiContext, 14f), 0)
                }
        }
    topRow.addView(titleLabel)

    val statusBadge =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background =
                GradientDrawable().apply {
                    setColor(VoidTheme.colorSurface)
                    cornerRadius = VoidTheme.dp(uiContext, 16f)
                }
            val padH = VoidTheme.dpToPx(uiContext, 14f)
            val padV = VoidTheme.dpToPx(uiContext, 8f)
            setPadding(padH, padV, padH, padV)
        }

    val batteryIcon =
        ImageView(uiContext).apply {
            setImageResource(R.drawable.icon_battery_full)
            setColorFilter(VoidTheme.colorText)
            val iconSize = VoidTheme.dpToPx(uiContext, 28f)
            layoutParams =
                LinearLayout.LayoutParams(iconSize, iconSize).apply {
                    rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                }
        }
    statusBadge.addView(batteryIcon)

    val batteryLabel =
        TextView(uiContext).apply {
            text = "100%"
            typeface = VoidTheme.typefaceMono
            textSize = 18f
            setTextColor(VoidTheme.colorText)
            setPadding(0, 0, VoidTheme.dpToPx(uiContext, 14f), 0)
        }
    statusBadge.addView(batteryLabel)

    val clockIcon =
        ImageView(uiContext).apply {
            setImageResource(R.drawable.icon_clock)
            setColorFilter(VoidTheme.colorText)
            val iconSize = VoidTheme.dpToPx(uiContext, 28f)
            layoutParams =
                LinearLayout.LayoutParams(iconSize, iconSize).apply {
                    rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                }
        }
    statusBadge.addView(clockIcon)

    val clockLabel =
        TextView(uiContext).apply {
            text = "12:00"
            typeface = VoidTheme.typefaceMono
            textSize = 18f
            setTextColor(VoidTheme.colorText)
        }
    statusBadge.addView(clockLabel)

    val thermalIcon =
        ImageView(uiContext).apply {
            setImageResource(R.drawable.icon_thermal)
            setColorFilter(VoidTheme.colorText)
            val iconSize = VoidTheme.dpToPx(uiContext, 28f)
            layoutParams =
                LinearLayout.LayoutParams(iconSize, iconSize).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 14f)
                    rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                }
            visibility = View.GONE
        }
    statusBadge.addView(thermalIcon)

    val thermalLabel =
        TextView(uiContext).apply {
            text = ""
            typeface = VoidTheme.typefaceMono
            textSize = 18f
            setTextColor(VoidTheme.colorText)
            visibility = View.GONE
        }
    statusBadge.addView(thermalLabel)

    val qualityBadge =
        TextView(uiContext).apply {
            text = ""
            typeface = VoidTheme.typefaceMono
            textSize = 16f
            setTextColor(VoidTheme.colorTextSecondary)
            visibility = View.GONE
            layoutParams =
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    leftMargin = VoidTheme.dpToPx(uiContext, 12f)
                }
        }
    statusBadge.addView(qualityBadge)

    topRow.addView(statusBadge)

    return ControlsTopRow(
        view = topRow,
        titleLabel = titleLabel,
        batteryIcon = batteryIcon,
        batteryLabel = batteryLabel,
        clockLabel = clockLabel,
        thermalIcon = thermalIcon,
        thermalLabel = thermalLabel,
        qualityBadge = qualityBadge,
    )
}
