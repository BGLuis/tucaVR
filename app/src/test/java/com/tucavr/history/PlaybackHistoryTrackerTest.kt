package com.tucavr.history

import com.tucavr.filebrowser.MediaEntry
import com.tucavr.filebrowser.MediaType
import com.tucavr.navigation.PlaybackSource
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class PlaybackHistoryTrackerTest {
    private class FakePlaybackHistoryDao : PlaybackHistoryDao {
        val saved = mutableListOf<PlaybackHistory>()
        var findByKeyCalls = 0
        var findByKeysCalls = 0

        override suspend fun upsert(entry: PlaybackHistory) {
            saved.removeAll { it.historyKey == entry.historyKey }
            saved.add(entry)
        }

        override suspend fun findByKey(key: String): PlaybackHistory? {
            findByKeyCalls++
            return saved.firstOrNull { it.historyKey == key }
        }

        override suspend fun findByKeys(keys: List<String>): List<PlaybackHistory> {
            findByKeysCalls++
            val keySet = keys.toSet()
            return saved.filter { it.historyKey in keySet }
        }

        override suspend fun listRecentFirst(): List<PlaybackHistory> {
            return saved.sortedByDescending { it.lastPlayedAt }
        }

        override suspend fun deleteByKey(key: String) {
            saved.removeAll { it.historyKey == key }
        }
    }

    private class FakeClock(var nowMs: Long = 0L) {
        fun advance(deltaMs: Long) {
            nowMs += deltaMs
        }
    }

    @Test
    fun `flushProgress forces save even when throttle is closed`() =
        runTest {
            val testDispatcher = StandardTestDispatcher(testScheduler)
            val testScope = TestScope(testDispatcher)
            val fakeDao = FakePlaybackHistoryDao()
            val fakeClock = FakeClock(1000L)
            val throttle = PlaybackProgressThrottle(minIntervalMs = 10_000L, nowMs = { fakeClock.nowMs })

            val tracker = PlaybackHistoryTracker(fakeDao, testScope, throttle)
            val source = PlaybackSource.LocalFile("/sdcard/Movies/test.mp4", 1024L)

            tracker.startTracking(source, "Test Movie")

            // Primeiro onProgress consome a janela inicial do throttle
            tracker.onProgress(1.0f, 100.0f)
            testScheduler.advanceUntilIdle()
            assertEquals(1, fakeDao.saved.size)
            assertEquals(1000L, fakeDao.saved.first().positionMs)

            // Avança apenas 2 segundos (throttle fechado para nova gravação por 10s)
            fakeClock.advance(2000L)
            tracker.onProgress(3.0f, 100.0f)
            testScheduler.advanceUntilIdle()
            // Posição continua 1000ms porque o throttle bloqueou
            assertEquals(1000L, fakeDao.saved.first().positionMs)

            // flushProgress deve ignorar o throttle e salvar a posição atual (ex: 3.5s)
            tracker.flushProgress(3.5f, 100.0f)
            testScheduler.advanceUntilIdle()
            assertEquals(3500L, fakeDao.saved.first().positionMs)
            assertEquals(100_000L, fakeDao.saved.first().durationMs)
        }

    @Test
    fun `stopTracking clears current tracking and ignores further onProgress`() =
        runTest {
            val testDispatcher = StandardTestDispatcher(testScheduler)
            val testScope = TestScope(testDispatcher)
            val fakeDao = FakePlaybackHistoryDao()
            val fakeClock = FakeClock(1000L)
            val throttle = PlaybackProgressThrottle(minIntervalMs = 10_000L, nowMs = { fakeClock.nowMs })

            val tracker = PlaybackHistoryTracker(fakeDao, testScope, throttle)
            val source = PlaybackSource.LocalFile("/sdcard/Movies/test2.mp4", 2048L)

            tracker.startTracking(source, "Test Movie 2")
            tracker.stopTracking()

            // Com tracking encerrado, onProgress e flushProgress não devem gravar nada
            tracker.onProgress(5.0f, 100.0f)
            tracker.flushProgress(5.0f, 100.0f)
            testScheduler.advanceUntilIdle()

            assertEquals(0, fakeDao.saved.size)
        }

    @Test
    fun `flushProgress does not save when totalSec is zero or negative`() =
        runTest {
            val testDispatcher = StandardTestDispatcher(testScheduler)
            val testScope = TestScope(testDispatcher)
            val fakeDao = FakePlaybackHistoryDao()
            val throttle = PlaybackProgressThrottle()

            val tracker = PlaybackHistoryTracker(fakeDao, testScope, throttle)
            val source = PlaybackSource.LocalFile("/sdcard/Movies/test3.mp4", 1024L)

            tracker.startTracking(source, "Test Movie 3")
            tracker.flushProgress(10.0f, 0.0f)
            testScheduler.advanceUntilIdle()

            assertEquals(0, fakeDao.saved.size)
        }

    @Test
    fun `findExistingForMediaEntries issues a single batch IN query for 60 entries`() =
        runTest {
            val testDispatcher = StandardTestDispatcher(testScheduler)
            val testScope = TestScope(testDispatcher)
            val fakeDao = FakePlaybackHistoryDao()
            val tracker = PlaybackHistoryTracker(fakeDao, testScope, PlaybackProgressThrottle())

            val entries =
                (1..60).map { i ->
                    MediaEntry(
                        name = "video_$i.mp4",
                        path = "/sdcard/Movies/video_$i.mp4",
                        sizeBytes = i * 1024L,
                        lastModified = 0L,
                        type = MediaType.VIDEO,
                    )
                }
            listOf(1, 25, 60).forEach { i ->
                val src = PlaybackSource.LocalFile("/sdcard/Movies/video_$i.mp4", i * 1024L)
                fakeDao.upsert(
                    PlaybackHistory(
                        historyKey = src.historyKey(),
                        title = "video_$i.mp4",
                        mediaPath = src.path,
                        positionMs = 15_000L * i,
                        durationMs = 120_000L,
                        lastPlayedAt = 1000L + i,
                        thumbnailPath = null,
                        sourceType = HistorySourceType.LOCAL,
                        serverInfo = null,
                    ),
                )
            }

            val result =
                tracker.findExistingForMediaEntries(entries) { entry ->
                    PlaybackSource.LocalFile(entry.path, entry.sizeBytes)
                }

            assertEquals(0, fakeDao.findByKeyCalls)
            assertEquals(1, fakeDao.findByKeysCalls)
            assertEquals(3, result.size)
            assertEquals(375_000L, result["/sdcard/Movies/video_25.mp4"]?.positionMs)
        }

    @Test
    fun `findExistingBatch skips DAO on empty list and chunks over 500 keys`() =
        runTest {
            val testDispatcher = StandardTestDispatcher(testScheduler)
            val testScope = TestScope(testDispatcher)
            val fakeDao = FakePlaybackHistoryDao()
            val tracker = PlaybackHistoryTracker(fakeDao, testScope, PlaybackProgressThrottle())

            assertTrue(tracker.findExistingBatch(emptyList()).isEmpty())
            assertEquals(0, fakeDao.findByKeysCalls)

            val sources = (1..1050).map { i -> PlaybackSource.LocalFile("/sdcard/v_$i.mp4", i.toLong()) }
            tracker.findExistingBatch(sources)
            assertEquals(3, fakeDao.findByKeysCalls)
        }
}
