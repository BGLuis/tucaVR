package com.tucavr.controls

import android.content.Context
import android.view.Gravity
import android.view.View
import android.widget.LinearLayout

internal fun createControlsButtonsRow(
    uiContext: Context,
    leftGroup: View,
    centerGroup: View,
    rightGroup: View,
): LinearLayout {
    val controlsRow =
        LinearLayout(uiContext).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams =
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                )
        }

    controlsRow.addView(leftGroup)

    // Flexible spacer between left and center
    controlsRow.addView(
        View(uiContext).apply {
            layoutParams = LinearLayout.LayoutParams(0, 0, 1.0f)
        },
    )

    controlsRow.addView(centerGroup)

    // Flexible spacer between center and right
    controlsRow.addView(
        View(uiContext).apply {
            layoutParams = LinearLayout.LayoutParams(0, 0, 1.0f)
        },
    )

    controlsRow.addView(rightGroup)

    return controlsRow
}
