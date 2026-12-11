package com.tucavr

import android.content.Context
import android.content.SharedPreferences

/**
 * The viewer's screen shape choices (curvature, aspect, bed mode), kept across restarts and applied to native at
 * startup. Unlike [ScreenTransformStore] they are global, not per environment.
 */
class ScreenPreferencesStore(
    private val prefs: SharedPreferences,
) {
    constructor(context: Context) : this(
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE),
    )

    /** Curvature levels; [value] is the native normalized curvature (`kCurvature*` in `screen_layout.h`). */
    enum class Curvature(
        val id: Int,
        val value: Float,
    ) {
        FLAT(0, 0.0f),
        MILD(1, 0.25f),
        MODERATE(2, 0.50f),
        STRONG(3, 0.85f),
        ;

        companion object {
            fun fromId(id: Int): Curvature = entries.firstOrNull { it.id == id } ?: FLAT
        }
    }

    /** A screen shape as width:height; [DEFAULT] (0:0) means the screen follows the content's own aspect. */
    data class Aspect(
        val width: Int,
        val height: Int,
    ) {
        val isDefault: Boolean get() = width == 0 || height == 0

        companion object {
            val DEFAULT = Aspect(0, 0)
        }
    }

    fun getCurvature(): Curvature = Curvature.fromId(prefs.getInt(KEY_CURVATURE, Curvature.FLAT.id))

    fun setCurvature(curvature: Curvature) {
        prefs.edit().putInt(KEY_CURVATURE, curvature.id).apply()
    }

    fun getAspect(): Aspect = sanitize(prefs.getInt(KEY_ASPECT_WIDTH, 0), prefs.getInt(KEY_ASPECT_HEIGHT, 0))

    /**
     * Stores [width]:[height], each term clamped to 1..[MAX_ASPECT_TERM] and the ratio to [MAX_ASPECT_RATIO] either
     * way; a term <= 0 stores [Aspect.DEFAULT].
     */
    fun setAspect(
        width: Int,
        height: Int,
    ): Aspect {
        val aspect = sanitize(width, height)
        prefs.edit()
            .putInt(KEY_ASPECT_WIDTH, aspect.width)
            .putInt(KEY_ASPECT_HEIGHT, aspect.height)
            .apply()
        return aspect
    }

    fun isBedMode(): Boolean = prefs.getBoolean(KEY_BED_MODE, false)

    fun setBedMode(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_BED_MODE, enabled).apply()
    }

    fun reset() {
        prefs.edit()
            .remove(KEY_CURVATURE)
            .remove(KEY_ASPECT_WIDTH)
            .remove(KEY_ASPECT_HEIGHT)
            .remove(KEY_BED_MODE)
            .apply()
    }

    private fun sanitize(
        width: Int,
        height: Int,
    ): Aspect =
        if (width <= 0 || height <= 0) {
            Aspect.DEFAULT
        } else {
            val w = width.coerceAtMost(MAX_ASPECT_TERM)
            val h = height.coerceAtMost(MAX_ASPECT_TERM)
            Aspect(w.coerceAtMost(h * MAX_ASPECT_RATIO), h.coerceAtMost(w * MAX_ASPECT_RATIO))
        }

    companion object {
        private const val PREFS_NAME = "screen_preferences"
        private const val KEY_CURVATURE = "curvature_level"
        private const val KEY_ASPECT_WIDTH = "aspect_width"
        private const val KEY_ASPECT_HEIGHT = "aspect_height"
        private const val KEY_BED_MODE = "bed_mode"

        /** Largest width or height term of a manual aspect. */
        const val MAX_ASPECT_TERM = 32

        /**
         * Widest manual shape, and its inverse the tallest: native draws no screen past `kMaxScreenAspect` and
         * `kMinScreenAspect` (`screen_layout.h`), so a stored ratio past them would change the menu label only.
         */
        const val MAX_ASPECT_RATIO = 20

        /** Menu order; mirrors `kScreenAspectPresets` in `native/include/screen_layout.h`. */
        val ASPECT_PRESETS =
            listOf(
                Aspect.DEFAULT,
                Aspect(16, 9),
                Aspect(2, 1),
                Aspect(4, 3),
                Aspect(12, 5),
                Aspect(1, 1),
                Aspect(9, 16),
            )
    }
}
