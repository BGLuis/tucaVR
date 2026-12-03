package com.tucavr.filebrowser

import android.content.ContextWrapper
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class NetworkFolderProberTest {
    private class SpyFolderMediaStatusDao(
        initial: Map<String, FolderMediaStatus> = emptyMap(),
    ) : FolderMediaStatusDao {
        val rows = initial.toMutableMap()
        var findCalls = 0
        var findByKeysCalls = 0
        var upsertCalls = 0
        var deleteByKeysCalls = 0

        override suspend fun upsert(entry: FolderMediaStatus) {
            upsertCalls++
            rows[entry.folderKey] = entry
        }

        override suspend fun find(key: String): FolderMediaStatus? {
            findCalls++
            return rows[key]
        }

        override suspend fun findByKeys(keys: List<String>): List<FolderMediaStatus> {
            findByKeysCalls++
            return keys.mapNotNull { rows[it] }
        }

        override suspend fun clearForSource(sourceKind: String) {
            rows.entries.removeAll { it.value.sourceKind == sourceKind }
        }

        override suspend fun deleteByKeys(keys: List<String>) {
            deleteByKeysCalls++
            keys.forEach { rows.remove(it) }
        }
    }

    private fun dirEntry(name: String) =
        MediaEntry(
            name = name,
            path = "root/$name",
            sizeBytes = 0L,
            lastModified = 0L,
            type = MediaType.DIRECTORY,
        )

    @Test
    fun pruneAndProbe_issuesAtMostTwoRoomQueriesForFiftyDirectories() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            val cached =
                (1..40).associate { i ->
                    val key = "smb:root/dir_$i"
                    key to
                        FolderMediaStatus(
                            folderKey = key,
                            hasPlayableMedia = i % 2 == 0,
                            scanCompletedFully = true,
                            lastCheckedAt = 1_000_000L,
                            sourceKind = "smb",
                        )
                }
            val dao = SpyFolderMediaStatusDao(cached)
            val prober = FolderProberImpl(daoProvider = { dao }, ioDispatcher = dispatcher, nowMs = { 1_000_500L })
            val entries = (1..50).map { dirEntry("dir_$it") } + MediaEntry("a.mp4", "root/a.mp4", 10L, 0L, MediaType.VIDEO)
            val context = ContextWrapper(null)

            val pruned =
                prober.pruneCachedEmptyFolders(
                    context = context,
                    entries = entries,
                    folderKeyFor = { "smb:${it.path}" },
                )
            assertEquals(31, pruned.size) // 20 non-empty cached + 10 uncached + 1 video

            val newlyEmpty = mutableListOf<String>()
            prober.probeUncachedFoldersProgressive(
                context = context,
                sourceKind = "smb",
                entries = pruned,
                folderKeyFor = { "smb:${it.path}" },
                scanFnFor = { entry -> { if (entry.name == "dir_41") "0\t1" else "1\t1" } },
                onFolderEmpty = { newlyEmpty.add(it) },
            )
            advanceUntilIdle()

            assertEquals(0, dao.findCalls)
            assertTrue("Expected <= 2 batch queries, got ${dao.findByKeysCalls}", dao.findByKeysCalls <= 2)
            assertEquals(listOf("root/dir_41"), newlyEmpty)
            assertFalse(dao.rows.getValue("smb:root/dir_41").hasPlayableMedia)
        }

    @Test
    fun pruneCachedEmptyFolders_chunksLargeDirectoryListsUnderSqliteLimit() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            val dao = SpyFolderMediaStatusDao()
            val prober = FolderProberImpl(daoProvider = { dao }, ioDispatcher = dispatcher)
            val entries = (1..1200).map { dirEntry("dir_$it") }

            prober.pruneCachedEmptyFolders(
                context = ContextWrapper(null),
                entries = entries,
                folderKeyFor = { "smb:${it.path}" },
            )

            assertEquals(0, dao.findCalls)
            assertEquals(3, dao.findByKeysCalls)
        }

    @Test
    fun invalidateFolders_clearsMemoryCacheSoNextPruneQueriesDao() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            val key = "smb:root/dir_1"
            val dao =
                SpyFolderMediaStatusDao(
                    mapOf(
                        key to
                            FolderMediaStatus(
                                folderKey = key,
                                hasPlayableMedia = false,
                                scanCompletedFully = true,
                                lastCheckedAt = 1_000L,
                                sourceKind = "smb",
                            ),
                    ),
                )
            val prober = FolderProberImpl(daoProvider = { dao }, ioDispatcher = dispatcher, nowMs = { 1_500L })
            val entries = listOf(dirEntry("dir_1"))
            val context = ContextWrapper(null)

            val firstPrune = prober.pruneCachedEmptyFolders(context, entries) { "smb:${it.path}" }
            assertTrue(firstPrune.isEmpty())

            prober.invalidateFolders(context, listOf(key))
            assertEquals(1, dao.deleteByKeysCalls)

            val afterInvalidate = prober.pruneCachedEmptyFolders(context, entries) { "smb:${it.path}" }
            assertEquals(1, afterInvalidate.size)
        }
}
