package com.tucavr.filebrowser

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeout
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Test
import java.util.concurrent.atomic.AtomicInteger

class FolderPreviewGeneratorMosaicTest {
    private fun video(
        name: String,
        size: Long = 100,
        mtime: Long = 1,
    ) = MediaEntry(name, "/movies/$name", size, mtime, MediaType.VIDEO)

    private val entries = listOf(video("a.mp4"), video("b.mp4"), video("c.mp4"), video("d.mp4"))

    @Test
    fun theFourTilesLoadAtTheSameTimeInsteadOfOneAfterAnother() =
        runBlocking {
            val started = AtomicInteger(0)
            val allStarted = CompletableDeferred<Unit>()

            // Each load waits for all four to have started: run one at a time, this never finishes.
            val tiles =
                withTimeout(2_000) {
                    withContext(Dispatchers.Default) {
                        FolderPreviewGenerator.loadTiles(entries) { entry ->
                            if (started.incrementAndGet() == entries.size) allStarted.complete(Unit)
                            allStarted.await()
                            entry.name
                        }
                    }
                }

            assertEquals(listOf("a.mp4", "b.mp4", "c.mp4", "d.mp4"), tiles)
        }

    @Test
    fun tilesThatFailAreLeftOutKeepingTheOrderOfTheOthers() =
        runBlocking {
            val tiles = FolderPreviewGenerator.loadTiles(entries) { entry -> entry.name.takeIf { it != "b.mp4" } }

            assertEquals(listOf("a.mp4", "c.mp4", "d.mp4"), tiles)
        }

    @Test
    fun theDiskKeyIsStableForAnUnchangedFolder() {
        assertEquals(
            FolderPreviewGenerator.mosaicCacheKey("/movies", entries),
            FolderPreviewGenerator.mosaicCacheKey("/movies", entries.map { it.copy() }),
        )
    }

    @Test
    fun theDiskKeyChangesWhenAPreviewFileChangesOrAnotherFolderHasTheSameFiles() {
        val key = FolderPreviewGenerator.mosaicCacheKey("/movies", entries)
        val rewritten = entries.toMutableList().apply { this[2] = video("c.mp4", size = 100, mtime = 2) }
        val replaced = entries.toMutableList().apply { this[3] = video("e.mp4") }

        assertNotEquals(key, FolderPreviewGenerator.mosaicCacheKey("/movies", rewritten))
        assertNotEquals(key, FolderPreviewGenerator.mosaicCacheKey("/movies", replaced))
        assertNotEquals(key, FolderPreviewGenerator.mosaicCacheKey("/series", entries))
    }
}
