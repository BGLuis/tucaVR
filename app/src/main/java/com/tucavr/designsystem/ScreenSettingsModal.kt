package com.tucavr.designsystem

import android.content.Context
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import com.tucavr.R
import com.tucavr.ScreenPreferencesStore
import com.tucavr.ScreenPreferencesStore.Aspect
import com.tucavr.ScreenPreferencesStore.Curvature

/**
 * Floating popup modal for Screen geometry, scale, distance, curvature, aspect, and bed mode settings.
 *
 * Placed above the controls bar in [com.tucavr.VRControlsPresentation].
 * Matches Figma specification (Player menu Tela #125:836). The aspect sections sit in a second column so the
 * panel still fits the 540 dp popup area without scrolling.
 */
class ScreenSettingsModal(
    context: Context,
    private var currentScaleX: Float,
    private var currentDistanceZ: Float,
    private var curvature: Curvature,
    private var aspect: Aspect,
    private var isBedMode: Boolean = false,
    private val onScaleSelected: (scaleX: Float) -> Unit,
    private val onDistanceSelected: (posZ: Float) -> Unit,
    private val onCurvatureSelected: (curvature: Curvature) -> Unit,
    // Returns the aspect actually applied (manual terms are clamped by the store).
    private val onAspectSelected: (width: Int, height: Int) -> Aspect,
    private val onBedModeToggled: ((bedMode: Boolean) -> Unit)? = null,
    private val onRecenter: () -> Unit,
    private val onDismiss: () -> Unit,
) : FrameLayout(context) {
    private data class ScaleOption(val scaleX: Float, val labelResId: Int)

    private data class DistanceOption(val posZ: Float, val labelResId: Int)

    private data class CurveOption(val curvature: Curvature, val labelResId: Int)

    private data class BedModeOption(val isBedMode: Boolean, val labelResId: Int)

    private val scaleOptions =
        listOf(
            ScaleOption(2.0f, R.string.player_menu_screen_size_small),
            ScaleOption(2.8f, R.string.player_menu_screen_size_medium),
            ScaleOption(4.0f, R.string.player_menu_screen_size_large),
            ScaleOption(6.0f, R.string.player_menu_screen_size_huge),
        )

    private val distanceOptions =
        listOf(
            DistanceOption(-1.8f, R.string.player_menu_screen_distance_near),
            DistanceOption(-2.4f, R.string.player_menu_screen_distance_default),
            DistanceOption(-3.5f, R.string.player_menu_screen_distance_far),
        )

    private val curveOptions =
        listOf(
            CurveOption(Curvature.FLAT, R.string.player_menu_screen_curve_flat),
            CurveOption(Curvature.MILD, R.string.player_menu_screen_curve_mild),
            CurveOption(Curvature.MODERATE, R.string.player_menu_screen_curve_moderate),
            CurveOption(Curvature.STRONG, R.string.player_menu_screen_curve_strong),
        )

    private val bedModeOptions =
        listOf(
            BedModeOption(false, R.string.player_menu_screen_bed_mode_off),
            BedModeOption(true, R.string.player_menu_screen_bed_mode_on),
        )

    private val scaleButtons = mutableListOf<Pair<Float, VoidButton>>()
    private val distanceButtons = mutableListOf<Pair<Float, VoidButton>>()
    private val curveButtons = mutableListOf<Pair<Curvature, VoidButton>>()
    private val bedModeButtons = mutableListOf<Pair<Boolean, VoidButton>>()
    private val aspectButtons = mutableListOf<Pair<Aspect, VoidButton>>()
    private lateinit var customWidthText: TextView
    private lateinit var customHeightText: TextView

    init {
        layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
        setBackgroundColor(Color.TRANSPARENT)
        isClickable = true
        setOnClickListener { onDismiss() }

        val panelWidth = VoidTheme.dpToPx(context, 1200f)
        val panel =
            LinearLayout(context).apply {
                orientation = LinearLayout.VERTICAL
                layoutParams =
                    LayoutParams(panelWidth, LayoutParams.WRAP_CONTENT).apply {
                        gravity = Gravity.CENTER
                    }
                background =
                    GradientDrawable().apply {
                        setColor(VoidTheme.colorSurface)
                        cornerRadius = VoidTheme.dp(context, 16f)
                        setStroke(VoidTheme.dpToPx(context, VoidTheme.borderWidthDp), VoidTheme.colorBorder)
                    }
                val pad = VoidTheme.dpToPx(context, 20f)
                setPadding(pad, pad, pad, pad)
                isClickable = true
                setOnClickListener { /* Consume click inside card */ }
            }

        // Header: Icon + Title + Close Button
        val header =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 14f)
                    }
            }

        val icon =
            ImageView(context).apply {
                setImageResource(R.drawable.icon_2d)
                setColorFilter(VoidTheme.colorText)
                val iconSize = VoidTheme.dpToPx(context, 28f)
                layoutParams =
                    LinearLayout.LayoutParams(iconSize, iconSize).apply {
                        rightMargin = VoidTheme.dpToPx(context, 10f)
                    }
            }
        header.addView(icon)

        val title =
            TextView(context).apply {
                text = context.getString(R.string.player_menu_screen_title)
                typeface = VoidTheme.typefaceTitle
                textSize = 22f
                setTextColor(VoidTheme.colorText)
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            }
        header.addView(title)

        val closeBtn =
            VoidIconButton(
                context,
                R.drawable.icon_x,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                val s = VoidTheme.dpToPx(context, 40f)
                layoutParams = LinearLayout.LayoutParams(s, s)
                setOnClickListener { onDismiss() }
            }
        header.addView(closeBtn)
        panel.addView(header)

        val columns =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    )
            }
        val leftColumn = createColumn(context, endMarginDp = 12f)
        val rightColumn = createColumn(context, endMarginDp = 0f)
        columns.addView(leftColumn)
        columns.addView(rightColumn)
        panel.addView(columns)

        // Section 1: Tamanho / Size
        leftColumn.addView(createSectionHeader(context.getString(R.string.player_menu_screen_size)))
        val scaleRow =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 12f)
                    }
            }
        for ((idx, opt) in scaleOptions.withIndex()) {
            val isSelected = kotlin.math.abs(currentScaleX - opt.scaleX) < 0.2f
            val btn =
                VoidButton(
                    context,
                    if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY,
                    isCompact = true,
                ).apply {
                    text = context.getString(opt.labelResId)
                    layoutParams =
                        LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                            if (idx > 0) leftMargin = VoidTheme.dpToPx(context, 8f)
                        }
                    setOnClickListener {
                        currentScaleX = opt.scaleX
                        onScaleSelected(opt.scaleX)
                        updateScaleButtonStyles()
                    }
                }
            scaleButtons.add(opt.scaleX to btn)
            scaleRow.addView(btn)
        }
        leftColumn.addView(scaleRow)

        // Section 2: Distância / Distance
        leftColumn.addView(createSectionHeader(context.getString(R.string.player_menu_screen_distance)))
        val distRow =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 12f)
                    }
            }
        for ((idx, opt) in distanceOptions.withIndex()) {
            val isSelected = kotlin.math.abs(currentDistanceZ - opt.posZ) < 0.3f
            val btn =
                VoidButton(
                    context,
                    if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY,
                    isCompact = true,
                ).apply {
                    text = context.getString(opt.labelResId)
                    layoutParams =
                        LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                            if (idx > 0) leftMargin = VoidTheme.dpToPx(context, 8f)
                        }
                    setOnClickListener {
                        currentDistanceZ = opt.posZ
                        onDistanceSelected(opt.posZ)
                        updateDistanceButtonStyles()
                    }
                }
            distanceButtons.add(opt.posZ to btn)
            distRow.addView(btn)
        }
        leftColumn.addView(distRow)

        // Section 3: Curvatura / Curvature
        leftColumn.addView(createSectionHeader(context.getString(R.string.player_menu_screen_curve)))
        val curveRow =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 16f)
                    }
            }
        for ((idx, opt) in curveOptions.withIndex()) {
            val isSelected = curvature == opt.curvature
            val btn =
                VoidButton(
                    context,
                    if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY,
                    isCompact = true,
                ).apply {
                    text = context.getString(opt.labelResId)
                    layoutParams =
                        LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                            if (idx > 0) leftMargin = VoidTheme.dpToPx(context, 8f)
                        }
                    setOnClickListener {
                        curvature = opt.curvature
                        onCurvatureSelected(opt.curvature)
                        updateCurveButtonStyles()
                    }
                }
            curveButtons.add(opt.curvature to btn)
            curveRow.addView(btn)
        }
        leftColumn.addView(curveRow)

        addAspectSections(context, rightColumn)

        // Bed Mode (3DoF reclined playback)
        rightColumn.addView(createSectionHeader(context.getString(R.string.player_menu_screen_bed_mode)))
        val bedModeRow =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 16f)
                    }
            }
        bedModeOptions.forEachIndexed { idx, opt ->
            val isSelected = isBedMode == opt.isBedMode
            val btn =
                VoidButton(
                    context,
                    if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY,
                    isCompact = true,
                ).apply {
                    text = context.getString(opt.labelResId)
                    layoutParams =
                        LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                            if (idx > 0) leftMargin = VoidTheme.dpToPx(context, 8f)
                        }
                    setOnClickListener {
                        isBedMode = opt.isBedMode
                        onBedModeToggled?.invoke(opt.isBedMode)
                        updateBedModeButtonStyles()
                    }
                }
            bedModeButtons.add(opt.isBedMode to btn)
            bedModeRow.addView(btn)
        }
        rightColumn.addView(bedModeRow)

        // Recenter Button
        val btnRecenter =
            VoidButton(context, VoidButtonStyle.SECONDARY).apply {
                text = context.getString(R.string.player_btn_recenter)
                setIcon(R.drawable.recenter)
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    )
                setOnClickListener {
                    onRecenter()
                }
            }
        panel.addView(btnRecenter)

        addView(panel)
    }

    private fun createColumn(
        context: Context,
        endMarginDp: Float,
    ): LinearLayout =
        LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams =
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                    rightMargin = VoidTheme.dpToPx(context, endMarginDp)
                }
        }

    private fun createButtonRow(
        context: Context,
        bottomMarginDp: Float,
    ): LinearLayout =
        LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams =
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    bottomMargin = VoidTheme.dpToPx(context, bottomMarginDp)
                }
        }

    private fun addAspectSections(
        context: Context,
        column: LinearLayout,
    ) {
        // Presets: Default plus the fixed ratios, four per row.
        column.addView(createSectionHeader(context.getString(R.string.player_menu_screen_aspect)))
        val presets = ScreenPreferencesStore.ASPECT_PRESETS
        presets.chunked(ASPECT_PRESETS_PER_ROW).forEachIndexed { rowIdx, rowPresets ->
            val isLastRow = rowIdx == (presets.size - 1) / ASPECT_PRESETS_PER_ROW
            val row = createButtonRow(context, bottomMarginDp = if (isLastRow) 12f else 8f)
            for (idx in 0 until ASPECT_PRESETS_PER_ROW) {
                val params =
                    LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                        if (idx > 0) leftMargin = VoidTheme.dpToPx(context, 8f)
                    }
                val preset = rowPresets.getOrNull(idx)
                if (preset == null) {
                    // Keeps a short last row on the same grid as the rows above it.
                    row.addView(View(context).apply { layoutParams = params })
                    continue
                }
                val btn =
                    VoidButton(context, aspectButtonStyle(preset), isCompact = true).apply {
                        text = aspectLabel(context, preset)
                        layoutParams = params
                        setOnClickListener { selectAspect(preset.width, preset.height) }
                    }
                aspectButtons.add(preset to btn)
                row.addView(btn)
            }
            column.addView(row)
        }

        // Manual width and height, stepped one unit at a time from the current shape (16:9 when following the content).
        column.addView(createSectionHeader(context.getString(R.string.player_menu_screen_aspect_custom)))
        val customRow = createButtonRow(context, bottomMarginDp = 16f)
        customWidthText = createAspectTermText(context)
        customHeightText = createAspectTermText(context)
        addAspectStepper(context, customRow, R.string.player_menu_screen_aspect_width, customWidthText, isWidth = true)
        addAspectStepper(context, customRow, R.string.player_menu_screen_aspect_height, customHeightText, isWidth = false)
        column.addView(customRow)
        updateCustomAspectTexts()
    }

    private fun addAspectStepper(
        context: Context,
        row: LinearLayout,
        labelResId: Int,
        valueText: TextView,
        isWidth: Boolean,
    ) {
        row.addView(
            TextView(context).apply {
                text = context.getString(labelResId)
                typeface = VoidTheme.typefaceBody
                textSize = 14f
                setTextColor(VoidTheme.colorTextSecondary)
                layoutParams =
                    LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                        rightMargin = VoidTheme.dpToPx(context, 6f)
                    }
            },
        )
        row.addView(createAspectStepButton(context, R.string.player_menu_screen_aspect_decrease, -1, isWidth))
        row.addView(valueText)
        row.addView(createAspectStepButton(context, R.string.player_menu_screen_aspect_increase, +1, isWidth))
    }

    private fun createAspectStepButton(
        context: Context,
        labelResId: Int,
        delta: Int,
        isWidth: Boolean,
    ): VoidButton =
        VoidButton(context, VoidButtonStyle.SECONDARY, isCompact = true).apply {
            text = context.getString(labelResId)
            layoutParams = LinearLayout.LayoutParams(VoidTheme.dpToPx(context, 52f), LinearLayout.LayoutParams.WRAP_CONTENT)
            setOnClickListener {
                val base = manualBase()
                val width = if (isWidth) (base.width + delta).coerceAtLeast(1) else base.width
                val height = if (isWidth) base.height else (base.height + delta).coerceAtLeast(1)
                selectAspect(width, height)
            }
        }

    private fun createAspectTermText(context: Context): TextView =
        TextView(context).apply {
            typeface = VoidTheme.typefaceMono
            textSize = 18f
            setTextColor(VoidTheme.colorText)
            gravity = Gravity.CENTER
            layoutParams = LinearLayout.LayoutParams(VoidTheme.dpToPx(context, 48f), LinearLayout.LayoutParams.WRAP_CONTENT)
        }

    private fun manualBase(): Aspect = if (aspect.isDefault) Aspect(16, 9) else aspect

    private fun selectAspect(
        width: Int,
        height: Int,
    ) {
        aspect = onAspectSelected(width, height)
        updateAspectButtonStyles()
        updateCustomAspectTexts()
    }

    private fun aspectLabel(
        context: Context,
        preset: Aspect,
    ): String =
        if (preset.isDefault) {
            context.getString(R.string.player_menu_screen_aspect_default)
        } else {
            context.getString(R.string.player_menu_screen_aspect_ratio_format, preset.width, preset.height)
        }

    private fun aspectButtonStyle(preset: Aspect): VoidButtonStyle =
        if (preset == aspect) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY

    private fun updateAspectButtonStyles() {
        for ((preset, btn) in aspectButtons) {
            btn.style = aspectButtonStyle(preset)
        }
    }

    private fun updateCustomAspectTexts() {
        val base = manualBase()
        customWidthText.text = base.width.toString()
        customHeightText.text = base.height.toString()
    }

    private fun createSectionHeader(title: String): TextView =
        TextView(context).apply {
            text = title
            typeface = VoidTheme.typefaceMono
            textSize = 13f
            setTextColor(VoidTheme.colorTextSecondary)
            layoutParams =
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    bottomMargin = VoidTheme.dpToPx(context, 6f)
                }
        }

    private fun updateScaleButtonStyles() {
        for ((scaleX, btn) in scaleButtons) {
            val isSelected = kotlin.math.abs(currentScaleX - scaleX) < 0.2f
            btn.style = if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
    }

    private fun updateDistanceButtonStyles() {
        for ((posZ, btn) in distanceButtons) {
            val isSelected = kotlin.math.abs(currentDistanceZ - posZ) < 0.3f
            btn.style = if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
    }

    private fun updateCurveButtonStyles() {
        for ((level, btn) in curveButtons) {
            val isSelected = curvature == level
            btn.style = if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
    }

    private fun updateBedModeButtonStyles() {
        for ((bedMode, btn) in bedModeButtons) {
            val isSelected = isBedMode == bedMode
            btn.style = if (isSelected) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
    }

    private companion object {
        const val ASPECT_PRESETS_PER_ROW = 4
    }
}
