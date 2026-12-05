package com.tucavr.filebrowser

import com.tucavr.TestPaths
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.util.concurrent.atomic.AtomicInteger

class ThumbnailGeneratorDecodeGateTest {
    @Test
    fun localDecodesNeverExceedTheConcurrencyCapEvenWhenAGridRequestsManyAtOnce() =
        runBlocking {
            val running = AtomicInteger(0)
            val peak = AtomicInteger(0)

            (1..12)
                .map {
                    async(Dispatchers.IO) {
                        ThumbnailGenerator.withLocalDecodePermit {
                            peak.accumulateAndGet(running.incrementAndGet(), ::maxOf)
                            delay(50)
                            running.decrementAndGet()
                        }
                    }
                }.awaitAll()

            assertTrue(
                "cap must stay <= 4, was ${ThumbnailGenerator.MAX_CONCURRENT_LOCAL_DECODES}",
                ThumbnailGenerator.MAX_CONCURRENT_LOCAL_DECODES <= 4,
            )
            assertEquals(ThumbnailGenerator.MAX_CONCURRENT_LOCAL_DECODES, peak.get())
        }

    // MediaMetadataRetriever and BitmapFactory are stubs on the JVM, so getThumbnail cannot run
    // here; this pins that its decodes go through the gate tested above.
    @Test
    fun getThumbnailDecodesVideosAndImagesOnlyInsideTheGate() {
        val source = File(TestPaths.mainSources, "com/tucavr/filebrowser/ThumbnailGenerator.kt").readText()
        val gated = source.substringAfter("withLocalDecodePermit {", missingDelimiterValue = "").substringBefore("} ?:")

        assertTrue("video decode must run inside withLocalDecodePermit", gated.contains("generateFrame(entry.path)"))
        assertTrue("image decode must run inside withLocalDecodePermit", gated.contains("PhotoDecoder.decodeThumbnail("))
        assertEquals("no ungated video decode", 1, source.split("generateFrame(entry.path)").size - 1)
        assertEquals("no ungated image decode", 1, source.split("PhotoDecoder.decodeThumbnail(").size - 1)
    }
}
