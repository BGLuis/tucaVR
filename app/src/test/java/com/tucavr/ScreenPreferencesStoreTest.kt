package com.tucavr

import com.tucavr.ScreenPreferencesStore.Aspect
import com.tucavr.ScreenPreferencesStore.Curvature
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class ScreenPreferencesStoreTest {
    @Test
    fun `a fresh install is flat, follows the content aspect and is not in bed mode`() {
        val store = ScreenPreferencesStore(FakeSharedPreferences())

        assertEquals(Curvature.FLAT, store.getCurvature())
        assertEquals(Aspect.DEFAULT, store.getAspect())
        assertFalse(store.isBedMode())
    }

    @Test
    fun `every curvature level reads back after a restart`() {
        val prefs = FakeSharedPreferences()
        for (level in Curvature.entries) {
            ScreenPreferencesStore(prefs).setCurvature(level)
            assertEquals(level, ScreenPreferencesStore(prefs).getCurvature())
        }
    }

    @Test
    fun `every aspect preset and a manual aspect read back after a restart`() {
        val prefs = FakeSharedPreferences()
        for (aspect in ScreenPreferencesStore.ASPECT_PRESETS + Aspect(21, 9)) {
            assertEquals(aspect, ScreenPreferencesStore(prefs).setAspect(aspect.width, aspect.height))
            assertEquals(aspect, ScreenPreferencesStore(prefs).getAspect())
        }
    }

    @Test
    fun `bed mode reads back after a restart`() {
        val prefs = FakeSharedPreferences()
        ScreenPreferencesStore(prefs).setBedMode(true)
        assertTrue(ScreenPreferencesStore(prefs).isBedMode())
        ScreenPreferencesStore(prefs).setBedMode(false)
        assertFalse(ScreenPreferencesStore(prefs).isBedMode())
    }

    @Test
    fun `the three choices are stored independently`() {
        val prefs = FakeSharedPreferences()
        ScreenPreferencesStore(prefs).apply {
            setCurvature(Curvature.STRONG)
            setAspect(4, 3)
            setBedMode(true)
        }

        val restarted = ScreenPreferencesStore(prefs)
        assertEquals(Curvature.STRONG, restarted.getCurvature())
        assertEquals(Aspect(4, 3), restarted.getAspect())
        assertTrue(restarted.isBedMode())
    }

    @Test
    fun `manual aspect terms are clamped and a missing term means default`() {
        val store = ScreenPreferencesStore(FakeSharedPreferences())

        assertEquals(Aspect(ScreenPreferencesStore.MAX_ASPECT_TERM, 9), store.setAspect(99, 9))
        // Ratios past the native clamp stop at 20:1 and 1:20.
        assertEquals(Aspect(20, 1), store.setAspect(32, 1))
        assertEquals(Aspect(1, 20), store.setAspect(1, 25))
        assertEquals(Aspect(20, 1), store.setAspect(21, 1))
        assertEquals(Aspect.DEFAULT, store.setAspect(16, 0))
        assertEquals(Aspect.DEFAULT, store.setAspect(-4, 3))
        assertEquals(Aspect.DEFAULT, store.getAspect())
    }

    @Test
    fun `an unknown stored curvature falls back to flat`() {
        val prefs = FakeSharedPreferences()
        prefs.edit().putInt("curvature_level", 42).apply()
        assertEquals(Curvature.FLAT, ScreenPreferencesStore(prefs).getCurvature())
    }

    @Test
    fun `reset restores the defaults`() {
        val store =
            ScreenPreferencesStore(FakeSharedPreferences()).apply {
                setCurvature(Curvature.MODERATE)
                setAspect(9, 16)
                setBedMode(true)
            }

        store.reset()

        assertEquals(Curvature.FLAT, store.getCurvature())
        assertEquals(Aspect.DEFAULT, store.getAspect())
        assertFalse(store.isBedMode())
    }

    @Test
    fun `curvature levels and aspect presets match the native screen layout`() {
        val header = File(TestPaths.moduleDir.parentFile, "native/include/screen_layout.h").readText()

        fun nativeFloat(name: String): Float =
            Regex("""$name = ([0-9.]+)f""").find(header)?.groupValues?.get(1)?.toFloat()
                ?: error("$name not found in screen_layout.h")
        assertEquals(nativeFloat("kCurvatureGentle"), Curvature.MILD.value, 0.0f)
        assertEquals(nativeFloat("kCurvatureModerate"), Curvature.MODERATE.value, 0.0f)
        assertEquals(nativeFloat("kCurvatureDeep"), Curvature.STRONG.value, 0.0f)

        val nativePresets =
            Regex("""kScreenAspectPresets\[] = \{(.*)};""").find(header)?.groupValues?.get(1)
                ?: error("kScreenAspectPresets not found in screen_layout.h")
        val parsed =
            Regex("""\{(\d+), (\d+)}""").findAll(nativePresets)
                .map { Aspect(it.groupValues[1].toInt(), it.groupValues[2].toInt()) }
                .toList()
        assertEquals(ScreenPreferencesStore.ASPECT_PRESETS, parsed)

        // A manual ratio past the native clamp would change the label but not the screen.
        val max = ScreenPreferencesStore.MAX_ASPECT_RATIO.toFloat()
        assertEquals(nativeFloat("kMinScreenAspect"), 1f / max, 1e-6f)
        assertEquals(nativeFloat("kMaxScreenAspect"), max, 0.0f)
    }

    @Test
    fun `the stored choices reach native at startup`() {
        val activity = File(TestPaths.mainSources, "com/tucavr/VRActivity.kt").readText()
        val startup =
            activity.substringAfter("fun applyPersistedSettingsToNative()", missingDelimiterValue = "")
                .substringBefore("\n    }\n")

        assertTrue(startup.contains("applyScreenPreferencesToNative()"))
        val apply =
            activity.substringAfter("fun applyScreenPreferencesToNative()", missingDelimiterValue = "")
                .substringBefore("\n    }\n")
        assertTrue(apply.contains("nativeSetScreenCurvature("))
        assertTrue(apply.contains("nativeSetScreenAspect("))
        assertTrue(apply.contains("nativeSetBedMode("))
    }
}
