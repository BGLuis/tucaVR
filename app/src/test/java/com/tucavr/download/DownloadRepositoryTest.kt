package com.tucavr.download

import com.tucavr.navigation.PlaybackSource
import com.tucavr.network.SftpServer
import com.tucavr.network.SmbServer
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * Testes unitários para [DownloadRepository] (Fase 0.4 Seção 4).
 * Valida o ciclo de vida completo de downloads com DAOs e Bridge simulados na JVM.
 */
class DownloadRepositoryTest {
    private class FakeDownloadDao : DownloadDao {
        val downloads = mutableListOf<Download>()

        override suspend fun upsert(download: Download) {
            downloads.removeAll { it.id == download.id }
            downloads.add(download)
        }

        override suspend fun findById(id: String): Download? {
            return downloads.firstOrNull { it.id == id }
        }

        override suspend fun listAll(): List<Download> {
            return downloads.toList()
        }

        override suspend fun listActive(): List<Download> {
            return downloads.filter { it.state == DownloadStatus.DOWNLOADING || it.state == DownloadStatus.QUEUED }
        }

        override suspend fun updateProgress(
            id: String,
            downloadedBytes: Long,
            state: String,
        ) {
            val idx = downloads.indexOfFirst { it.id == id }
            if (idx != -1) {
                val current = downloads[idx]
                downloads[idx] = current.copy(downloadedBytes = downloadedBytes, state = state)
            }
        }

        override suspend fun updateCompleted(
            id: String,
            completedAt: Long,
            state: String,
        ) {
            val idx = downloads.indexOfFirst { it.id == id }
            if (idx != -1) {
                val current = downloads[idx]
                downloads[idx] = current.copy(completedAt = completedAt, state = state, downloadedBytes = current.totalBytes)
            }
        }

        override suspend fun updateFailed(
            id: String,
            errorMessage: String,
            state: String,
        ) {
            val idx = downloads.indexOfFirst { it.id == id }
            if (idx != -1) {
                val current = downloads[idx]
                downloads[idx] = current.copy(errorMessage = errorMessage, state = state)
            }
        }

        override suspend fun deleteById(id: String) {
            downloads.removeAll { it.id == id }
        }

        override suspend fun clearCompleted() {
            downloads.removeAll { it.state == DownloadStatus.COMPLETED }
        }
    }

    private class FakeNativeDownloadBridge : NativeDownloadBridge {
        val enqueued = mutableListOf<Triple<String, String, String>>()
        val paused = mutableListOf<String>()
        val resumed = mutableListOf<String>()
        val cancelled = mutableListOf<String>()
        val statsMap = mutableMapOf<String, LongArray>()
        var playbackActive: Boolean = false
        var enqueueResult = 0
        var resumeResult = 0

        override fun nativeEnqueue(
            id: String,
            uri: String,
            dest: String,
        ): Int {
            enqueued.add(Triple(id, uri, dest))
            return enqueueResult
        }

        override fun nativePause(id: String): Int {
            paused.add(id)
            return 0
        }

        override fun nativeResume(id: String): Int {
            resumed.add(id)
            return resumeResult
        }

        override fun nativeCancel(id: String): Int {
            cancelled.add(id)
            return 0
        }

        override fun nativeGetStats(id: String): LongArray? {
            return statsMap[id]
        }

        override fun nativeSetPlaybackActive(active: Boolean) {
            playbackActive = active
        }
    }

    @Test
    fun `enqueue rejects download when disk space is insufficient`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            // 1 GB disponível no disco, menor que o buffer de 2 GB
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 1L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )

            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = diskSpaceManager,
                )

            val source = PlaybackSource.Http("https://example.com/movie.mp4")
            val result = repo.enqueue(source, "movie.mp4", sourceSize = 500L * 1024 * 1024)

            assertTrue(result.isFailure)
            assertTrue(result.exceptionOrNull() is InsufficientSpaceException)
            assertEquals(0, fakeDao.downloads.size)
            assertEquals(0, fakeBridge.enqueued.size)
        }

    @Test
    fun `enqueue succeeds when space is sufficient and notifies bridge and dao`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            // 20 GB disponível no disco
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 20L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )

            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = diskSpaceManager,
                )

            val source = PlaybackSource.Http("https://example.com/sample.mp4")
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl")
            tempDir.mkdirs()

            val result = repo.enqueue(source, "sample.mp4", sourceSize = 100L * 1024 * 1024, customDestDir = tempDir)

            assertTrue(result.isSuccess)
            val download = result.getOrNull()
            assertNotNull(download)
            assertEquals("sample.mp4", download?.displayName)
            assertEquals(DownloadStatus.QUEUED, download?.state)
            assertEquals(1, fakeDao.downloads.size)
            assertEquals(1, fakeBridge.enqueued.size)
        }

    @Test
    fun `credentials reach the native manager but are never stored`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val server =
                SftpServer(
                    id = "s1",
                    name = "SFTP",
                    host = "nas",
                    port = 22,
                    username = "u",
                    password = "secret",
                    privateKey = "PEM-KEY",
                )
            val source = PlaybackSource.Sftp(server, "/v.mp4")
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = DiskSpaceManager(spaceProvider = { DiskSpaceInfo(100L shl 30, 100L shl 30) }),
                    resolveSource = { if (it.sourceUri == "s1|/v.mp4") source else null },
                )
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl")

            repo.enqueue(source, "v.mp4", customDestDir = tempDir)

            val stored = fakeDao.downloads.single()
            assertEquals("s1|/v.mp4", stored.sourceUri)
            assertFalse(stored.toString().contains("secret") || stored.toString().contains("PEM-KEY"))

            // The app restarted: the native manager no longer knows the task.
            fakeBridge.resumeResult = -1
            repo.resume(stored.id)

            assertEquals(2, fakeBridge.enqueued.size)
            assertEquals(source.toDownloadInternalUri(), fakeBridge.enqueued.last().second)
            assertEquals(DownloadStatus.QUEUED, fakeDao.downloads.single().state)
        }

    @Test
    fun `resuming a download whose server was deleted fails instead of waiting forever`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge().apply { resumeResult = -1 }
            val repo = DownloadRepository(context = null, dao = fakeDao, bridge = fakeBridge, resolveSource = { null })
            fakeDao.upsert(
                Download(
                    id = "gone",
                    sourceUri = "deleted-server|/v.mp4",
                    sourceType = "SMB",
                    destinationPath = "/tmp/v.mp4",
                    displayName = "v.mp4",
                    totalBytes = 10L,
                    downloadedBytes = 5L,
                    state = DownloadStatus.PAUSED,
                    createdAt = 1L,
                ),
            )

            repo.resume("gone")

            assertEquals(DownloadStatus.FAILED, fakeDao.downloads.single().state)
            assertTrue(fakeBridge.enqueued.isEmpty())
        }

    @Test
    fun `a task the native manager rejects is shown as failed instead of queued forever`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge().apply { enqueueResult = -1 }
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 20L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )
            val repo = DownloadRepository(context = null, dao = fakeDao, bridge = fakeBridge, diskSpaceManager = diskSpaceManager)
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl")

            val result = repo.enqueue(PlaybackSource.Http("https://example.com/a.mp4"), "a.mp4", customDestDir = tempDir)

            assertTrue(result.isFailure)
            assertEquals(DownloadStatus.FAILED, fakeDao.downloads.single().state)

            fakeBridge.resumeResult = -1
            repo.resume(fakeDao.downloads.single().id)

            assertEquals(DownloadStatus.FAILED, fakeDao.downloads.single().state)
        }

    @Test
    fun `enqueue neutralizes a traversal-only display name and keeps the file inside destDir`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 20L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = diskSpaceManager,
                )

            val source = PlaybackSource.Http("https://example.com/evil")
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl_traversal")
            tempDir.mkdirs()

            val result = repo.enqueue(source, "..", sourceSize = 1024L, customDestDir = tempDir)

            assertTrue(result.isSuccess)
            val destFile = File(result.getOrNull()!!.destinationPath)
            assertEquals(
                tempDir.toPath().toAbsolutePath().normalize(),
                destFile.toPath().toAbsolutePath().normalize().parent,
            )
            assertTrue(destFile.name != "..")
        }

    @Test
    fun `enqueue keeps a normal display name unchanged inside destDir`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 20L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = diskSpaceManager,
                )

            val source = PlaybackSource.Http("https://example.com/meu%20filme.mp4")
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl_normal")
            tempDir.mkdirs()

            val result = repo.enqueue(source, "meu filme legal.mp4", sourceSize = 1024L, customDestDir = tempDir)

            assertTrue(result.isSuccess)
            val destFile = File(result.getOrNull()!!.destinationPath)
            assertEquals("meu filme legal.mp4", destFile.name)
            assertEquals(
                tempDir.toPath().toAbsolutePath().normalize(),
                destFile.toPath().toAbsolutePath().normalize().parent,
            )
        }

    @Test
    fun `enqueue links a network source to its serverId`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 20L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = diskSpaceManager,
                )

            val server =
                SmbServer(
                    id = "smb-server-42",
                    name = "NAS",
                    host = "192.168.1.10",
                    port = 445,
                    share = "media",
                    username = "",
                    password = "",
                    domain = "",
                )
            val source = PlaybackSource.Smb(server, "/filmes/exemplo.mp4")
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl_serverid")
            tempDir.mkdirs()

            val result = repo.enqueue(source, "exemplo.mp4", sourceSize = 1024L, customDestDir = tempDir)

            assertTrue(result.isSuccess)
            assertEquals("smb-server-42", result.getOrNull()?.serverId)
        }

    @Test
    fun `enqueue leaves serverId null for a direct http source`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val diskSpaceManager =
                DiskSpaceManager(
                    spaceProvider = { DiskSpaceInfo(availableBytes = 20L * 1024 * 1024 * 1024, totalBytes = 64L * 1024 * 1024 * 1024) },
                )
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager = diskSpaceManager,
                )

            val source = PlaybackSource.Http("https://example.com/direto.mp4")
            val tempDir = File(System.getProperty("java.io.tmpdir"), "tucavr_test_dl_serverid_null")
            tempDir.mkdirs()

            val result = repo.enqueue(source, "direto.mp4", sourceSize = 1024L, customDestDir = tempDir)

            assertTrue(result.isSuccess)
            assertEquals(null, result.getOrNull()?.serverId)
        }

    @Test
    fun `pause updates dao and notifies bridge`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager =
                        DiskSpaceManager(
                            spaceProvider = { DiskSpaceInfo(100L * 1024 * 1024 * 1024, 100L * 1024 * 1024 * 1024) },
                        ),
                )

            val d =
                Download(
                    id = "d1",
                    sourceUri = "http://example.com/v.mp4",
                    sourceType = "HTTP",
                    destinationPath = "/tmp/v.mp4",
                    displayName = "v.mp4",
                    totalBytes = 1000L,
                    downloadedBytes = 200L,
                    state = DownloadStatus.DOWNLOADING,
                    createdAt = 100L,
                )
            fakeDao.upsert(d)

            repo.pause("d1")

            assertEquals(listOf("d1"), fakeBridge.paused)
            val updated = fakeDao.findById("d1")
            assertEquals(DownloadStatus.PAUSED, updated?.state)
        }

    @Test
    fun `resume updates dao and notifies bridge`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager =
                        DiskSpaceManager(
                            spaceProvider = { DiskSpaceInfo(100L * 1024 * 1024 * 1024, 100L * 1024 * 1024 * 1024) },
                        ),
                )

            val d =
                Download(
                    id = "d2",
                    sourceUri = "http://example.com/v2.mp4",
                    sourceType = "HTTP",
                    destinationPath = "/tmp/v2.mp4",
                    displayName = "v2.mp4",
                    totalBytes = 1000L,
                    downloadedBytes = 500L,
                    state = DownloadStatus.PAUSED,
                    createdAt = 100L,
                )
            fakeDao.upsert(d)

            repo.resume("d2")

            assertEquals(listOf("d2"), fakeBridge.resumed)
            val updated = fakeDao.findById("d2")
            assertEquals(DownloadStatus.QUEUED, updated?.state)
        }

    @Test
    fun `cancel updates dao and notifies bridge`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager =
                        DiskSpaceManager(
                            spaceProvider = { DiskSpaceInfo(100L * 1024 * 1024 * 1024, 100L * 1024 * 1024 * 1024) },
                        ),
                )

            val d =
                Download(
                    id = "d3",
                    sourceUri = "http://example.com/v3.mp4",
                    sourceType = "HTTP",
                    destinationPath = "/tmp/v3.mp4",
                    displayName = "v3.mp4",
                    totalBytes = 1000L,
                    downloadedBytes = 100L,
                    state = DownloadStatus.DOWNLOADING,
                    createdAt = 100L,
                )
            fakeDao.upsert(d)

            repo.cancel("d3")

            assertEquals(listOf("d3"), fakeBridge.cancelled)
            val updated = fakeDao.findById("d3")
            assertEquals(DownloadStatus.CANCELLED, updated?.state)
        }

    @Test
    fun `syncActiveDownloads updates progress and marks completed when bridge reports completion`() =
        runTest {
            val fakeDao = FakeDownloadDao()
            val fakeBridge = FakeNativeDownloadBridge()
            val repo =
                DownloadRepository(
                    context = null,
                    dao = fakeDao,
                    bridge = fakeBridge,
                    diskSpaceManager =
                        DiskSpaceManager(
                            spaceProvider = { DiskSpaceInfo(100L * 1024 * 1024 * 1024, 100L * 1024 * 1024 * 1024) },
                        ),
                )

            val d =
                Download(
                    id = "d4",
                    sourceUri = "http://example.com/v4.mp4",
                    sourceType = "HTTP",
                    destinationPath = "/tmp/v4.mp4",
                    displayName = "v4.mp4",
                    totalBytes = 1000L,
                    downloadedBytes = 500L,
                    state = DownloadStatus.DOWNLOADING,
                    createdAt = 100L,
                )
            fakeDao.upsert(d)

            // Simula stats do motor nativo: 1000 bytes baixados, 1000 total, 0 velocidade, estado 3 = COMPLETED
            fakeBridge.statsMap["d4"] = longArrayOf(1000L, 1000L, 0L, 3L)

            repo.syncActiveDownloads()

            // Como foi concluído, o DAO deve ter sido atualizado para COMPLETED
            val updated = fakeDao.findById("d4")
            assertEquals(DownloadStatus.COMPLETED, updated?.state)
            assertEquals(1000L, updated?.downloadedBytes)
        }
}
