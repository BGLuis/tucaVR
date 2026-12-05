package com.tucavr.filebrowser

import android.content.ComponentCallbacks2
import com.tucavr.TestPaths
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * The RAM caches themselves are android.util.LruCache, a stub on the JVM, so this pins the level
 * policy and the VRActivity hook; the real eviction under memory pressure needs the headset.
 */
class ThumbnailCacheTrimTest {
    @Test
    fun hiddenOrBackgroundedUiEmptiesTheThumbnailCaches() {
        assertEquals(0f, ThumbnailCache.retainedFractionFor(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN))
        assertEquals(0f, ThumbnailCache.retainedFractionFor(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND))
        assertEquals(0f, ThumbnailCache.retainedFractionFor(ComponentCallbacks2.TRIM_MEMORY_COMPLETE))
    }

    @Test
    fun runningLowOnOlderReleasesHalvesThemWhileTheUiIsStillShown() {
        assertEquals(0.5f, ThumbnailCache.retainedFractionFor(ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE))
        assertEquals(0.5f, ThumbnailCache.retainedFractionFor(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL))
    }

    @Test
    fun anUnknownLowLevelKeepsEverything() {
        assertEquals(1f, ThumbnailCache.retainedFractionFor(0))
    }

    @Test
    fun theActivityForwardsTrimMemoryToTheThumbnailCaches() {
        val source = File(TestPaths.mainSources, "com/tucavr/VRActivity.kt").readText()
        val body = source.substringAfter("override fun onTrimMemory(level: Int) {", missingDelimiterValue = "").substringBefore("\n    }")

        assertTrue("VRActivity must override onTrimMemory", body.isNotEmpty())
        assertTrue("onTrimMemory must call super", body.contains("super.onTrimMemory(level)"))
        assertTrue("onTrimMemory must trim the thumbnail caches", body.contains("ThumbnailCache.onTrimMemory(level)"))
    }
}
