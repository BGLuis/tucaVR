package com.tucavr.filebrowser

import com.tucavr.history.HistorySourceType
import com.tucavr.history.PlaybackHistory
import com.tucavr.history.PlaybackHistoryDao
import com.tucavr.history.PlaybackHistoryTracker
import com.tucavr.history.PlaybackProgressThrottle
import com.tucavr.history.historyKey
import com.tucavr.navigation.PlaybackSource
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

@OptIn(ExperimentalCoroutinesApi::class)
class LocalDirectoryLoaderTest {
    private class SpyHistoryDao(
        entries: List<PlaybackHistory> = emptyList(),
    ) : PlaybackHistoryDao {
        private val byKey = entries.associateBy { it.historyKey }.toMutableMap()
        var findByKeyCalls = 0
        var findByKeysCalls = 0

        override suspend fun upsert(entry: PlaybackHistory) {
            byKey[entry.historyKey] = entry
        }

        override suspend fun findByKey(key: String): PlaybackHistory? {
            findByKeyCalls++
            return byKey[key]
        }

        override suspend fun findByKeys(keys: List<String>): List<PlaybackHistory> {
            findByKeysCalls++
            return keys.mapNotNull { byKey[it] }
        }

        override suspend fun listRecentFirst(): List<PlaybackHistory> = byKey.values.toList()

        override suspend fun deleteByKey(key: String) {
            byKey.remove(key)
        }
    }

    @Test
    fun loadDirectory_emitsEntriesWithSingleBatchQueryBeforeFolderSummariesComplete() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            val historySrc = PlaybackSource.LocalFile("/sdcard/Movies/clip_5.mp4", 500L)
            val dao =
                SpyHistoryDao(
                    listOf(
                        PlaybackHistory(
                            historyKey = historySrc.historyKey(),
                            title = "clip_5.mp4",
                            mediaPath = historySrc.path,
                            positionMs = 30_000L,
                            durationMs = 120_000L,
                            lastPlayedAt = 42_000L,
                            thumbnailPath = null,
                            sourceType = HistorySourceType.LOCAL,
                            serverInfo = null,
                        ),
                    ),
                )
            val tracker = PlaybackHistoryTracker(dao, TestScope(dispatcher), PlaybackProgressThrottle(), dispatcher)
            val summaryGate = CompletableDeferred<Unit>()
            val raw =
                (1..60).map { i ->
                    MediaEntry("clip_$i.mp4", "/sdcard/Movies/clip_$i.mp4", i * 100L, 0L, MediaType.VIDEO)
                } +
                    (1..10).map { i ->
                        MediaEntry("sub_$i", "/sdcard/Movies/sub_$i", 0L, 0L, MediaType.DIRECTORY)
                    }

            val emissions = mutableListOf<Pair<List<MediaEntry>, Map<String, FolderSummary>>>()
            val loader =
                LocalDirectoryLoader(
                    scope = this,
                    ioDispatcher = dispatcher,
                    listMedia = { raw },
                    batchHistoryFor = { entries ->
                        tracker.findExistingForMediaEntries(entries) { PlaybackSource.LocalFile(it.path, it.sizeBytes) }
                    },
                    folderSummaryFor = { path ->
                        summaryGate.await()
                        FolderSummary(
                            totalItems = 3,
                            videoCount = 2,
                            audioCount = 0,
                            imageCount = 1,
                            previewEntries = emptyList(),
                            available3DFormats = emptySet(),
                            hasPlayableMediaWithinDepth = path != "/sdcard/Movies/sub_1",
                        )
                    },
                )

            loader.loadDirectory(File("/sdcard/Movies")) { entries, summaries ->
                emissions.add(entries to summaries)
            }
            testScheduler.runCurrent()
            advanceUntilIdle() // stops at summaryGate.await() after first emission!

            assertEquals(1, emissions.size)
            assertEquals(0, dao.findByKeyCalls)
            assertEquals(1, dao.findByKeysCalls)
            assertTrue(emissions[0].second.isEmpty())
            val clip5 = emissions[0].first.single { it.name == "clip_5.mp4" }
            assertEquals(0.25f, clip5.progressFraction!!, 0.0001f)
            assertEquals(42_000L, clip5.lastPlayedAt)

            summaryGate.complete(Unit)
            advanceUntilIdle()

            assertEquals(2, emissions.size)
            assertEquals(10, emissions[1].second.size)
            assertEquals(3, emissions[1].first.single { it.name == "sub_2" }.itemCount)
        }

    @Test
    fun loadDirectory_cancelsInFlightLoadOnNavigation() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            val firstListGate = CompletableDeferred<List<MediaEntry>>()
            val emissions = mutableListOf<List<MediaEntry>>()

            val loader =
                LocalDirectoryLoader(
                    scope = this,
                    ioDispatcher = dispatcher,
                    listMedia = { dir ->
                        if (dir.path == "/sdcard/Slow") {
                            firstListGate.await()
                        } else {
                            listOf(MediaEntry("fast.mp4", "/sdcard/Fast/fast.mp4", 10L, 0L, MediaType.VIDEO))
                        }
                    },
                    batchHistoryFor = { emptyMap() },
                    folderSummaryFor = { null },
                )

            loader.loadDirectory(File("/sdcard/Slow")) { entries, _ -> emissions.add(entries) }
            testScheduler.runCurrent()

            loader.loadDirectory(File("/sdcard/Fast")) { entries, _ -> emissions.add(entries) }
            advanceUntilIdle()

            firstListGate.complete(listOf(MediaEntry("stale.mp4", "/sdcard/Slow/stale.mp4", 10L, 0L, MediaType.VIDEO)))
            advanceUntilIdle()

            assertEquals(1, emissions.size)
            assertFalse(emissions.flatten().any { it.name == "stale.mp4" })
            assertEquals("fast.mp4", emissions.single().single().name)
        }
}
