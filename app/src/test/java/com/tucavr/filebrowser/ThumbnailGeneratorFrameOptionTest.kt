package com.tucavr.filebrowser

import android.media.MediaMetadataRetriever
import com.tucavr.TestPaths
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class ThumbnailGeneratorFrameOptionTest {
    @Test
    fun keyframeIsTriedFirstAndTheExactFrameIsNeverDecodedWhenItSucceeds() {
        val tried = mutableListOf<Int>()

        val frame =
            ThumbnailGenerator.firstFrame { option ->
                tried += option
                "frame@$option"
            }

        assertEquals(listOf(MediaMetadataRetriever.OPTION_CLOSEST_SYNC), tried)
        assertEquals("frame@${MediaMetadataRetriever.OPTION_CLOSEST_SYNC}", frame)
    }

    @Test
    fun exactFrameIsOnlyTheFallbackWhenNoKeyframeIsReturned() {
        val tried = mutableListOf<Int>()

        val frame =
            ThumbnailGenerator.firstFrame { option ->
                tried += option
                if (option == MediaMetadataRetriever.OPTION_CLOSEST) "exact" else null
            }

        assertEquals(listOf(MediaMetadataRetriever.OPTION_CLOSEST_SYNC, MediaMetadataRetriever.OPTION_CLOSEST), tried)
        assertEquals("exact", frame)
    }

    // MediaMetadataRetriever is a stub on the JVM, so generateFrame cannot run here; this pins
    // that it fetches frames only through firstFrame, in the order tested above.
    @Test
    fun generateFrameFetchesFramesOnlyThroughFirstFrame() {
        val source = File(TestPaths.mainSources, "com/tucavr/filebrowser/ThumbnailGenerator.kt").readText()

        assertTrue(source.contains("firstFrame { option -> captureFrame(retriever, targetUs, option) }"))
        assertEquals("captureFrame: its definition and the firstFrame call", 2, source.split("captureFrame(").size - 1)
        assertEquals(
            "OPTION_CLOSEST is only named in FRAME_OPTIONS_IN_ORDER",
            1,
            Regex("""MediaMetadataRetriever\.OPTION_CLOSEST\b""").findAll(source).count(),
        )
    }
}
