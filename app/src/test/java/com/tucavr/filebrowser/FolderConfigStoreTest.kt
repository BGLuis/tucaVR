package com.tucavr.filebrowser

import com.tucavr.FakeSharedPreferences
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class FolderConfigStoreTest {
    @Test
    fun defaultFolderConfigHasSensibleDefaults() {
        val config = FolderConfig()
        assertEquals(SortBy.NAME, config.sortBy)
        assertTrue(config.ascending)
        assertEquals(ViewMode.GRID, config.viewMode)
    }

    @Test
    fun jsonSerializationAndDeserializationPreservesState() {
        val config =
            FolderConfig(
                sortBy = SortBy.LAST_PLAYED,
                ascending = false,
                viewMode = ViewMode.LIST,
            )

        val jsonStr = FolderConfigStore.toJson(config)
        val parsed = FolderConfigStore.parseJson(jsonStr)!!

        assertEquals(SortBy.LAST_PLAYED, parsed.sortBy)
        assertFalse(parsed.ascending)
        assertEquals(ViewMode.LIST, parsed.viewMode)
    }

    @Test
    fun handlesCorruptJsonGracefullyWithDefaults() {
        val corruptJson = "invalid text without brackets"
        assertEquals(null, FolderConfigStore.parseJson(corruptJson))
    }

    @Test
    fun getConfigForNetworkUriPerformsZeroLocalFileChecks() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            var fileReads = 0
            var fileWrites = 0
            val prefs = FakeSharedPreferences()
            val store =
                FolderConfigStore(
                    prefs = prefs,
                    ioDispatcher = dispatcher,
                    localFileReader = {
                        fileReads++
                        null
                    },
                    localFileWriter = { _, _ -> fileWrites++ },
                )

            val initial = store.getConfigFor("smb://nas/movies")
            assertEquals(FolderConfig(), initial)
            assertEquals(0, fileReads)

            val updated = FolderConfig(sortBy = SortBy.DATE, ascending = false, viewMode = ViewMode.LIST)
            store.saveConfigFor("smb://nas/movies", updated)
            advanceUntilIdle()

            assertEquals(0, fileReads)
            assertEquals(0, fileWrites)
            assertEquals(updated, store.getConfigFor("smb://nas/movies"))
            assertEquals(updated, store.loadConfigFor("smb://nas/movies"))
            assertEquals(0, fileReads)

            // Relative non-local network keys (e.g. WebDAV/NFS) must also skip File I/O.
            store.saveConfigFor("webdav_srv1_movies", updated)
            advanceUntilIdle()
            assertEquals(updated, store.getConfigFor("webdav_srv1_movies"))
            assertEquals(updated, store.loadConfigFor("webdav_srv1_movies"))
            assertEquals(0, fileReads)
            assertEquals(0, fileWrites)
        }

    @Test
    fun getConfigForLocalPathSkipsUiThreadDiskIoAndLoadConfigForReadsOnIoDispatcher() =
        runTest {
            val dispatcher = StandardTestDispatcher(testScheduler)
            var fileReads = 0
            var fileWrites = 0
            val diskConfig = FolderConfig(sortBy = SortBy.SIZE, ascending = false, viewMode = ViewMode.LIST)
            val prefs = FakeSharedPreferences()
            val store =
                FolderConfigStore(
                    prefs = prefs,
                    ioDispatcher = dispatcher,
                    localFileReader = {
                        fileReads++
                        diskConfig
                    },
                    localFileWriter = { _, _ -> fileWrites++ },
                )

            // Synchronous call must never touch java.io.File on caller thread.
            assertEquals(FolderConfig(), store.getConfigFor("/sdcard/Movies"))
            assertEquals(0, fileReads)

            // Async load reads once on ioDispatcher and caches in memory + SharedPreferences.
            assertEquals(diskConfig, store.loadConfigFor("/sdcard/Movies"))
            assertEquals(1, fileReads)
            assertEquals(diskConfig, store.getConfigFor("/sdcard/Movies"))
            assertEquals(diskConfig, store.loadConfigFor("/sdcard/Movies"))
            assertEquals(1, fileReads)

            val newConfig = FolderConfig(sortBy = SortBy.NAME, ascending = true, viewMode = ViewMode.GRID)
            store.saveConfigFor("/sdcard/Movies", newConfig)
            assertEquals(newConfig, store.getConfigFor("/sdcard/Movies"))
            assertEquals(0, fileWrites)
            advanceUntilIdle()
            assertEquals(1, fileWrites)
        }
}
