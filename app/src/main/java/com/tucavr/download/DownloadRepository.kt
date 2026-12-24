package com.tucavr.download

import android.content.Context
import android.content.Intent
import android.os.Environment
import com.tucavr.history.AppDatabase
import com.tucavr.navigation.PlaybackSource
import com.tucavr.network.FtpCredentialStore
import com.tucavr.network.SftpCredentialStore
import com.tucavr.network.SmbCredentialStore
import com.tucavr.playlist.PlaylistItem
import com.tucavr.playlist.toPlaybackSource
import com.tucavr.playlist.toPlaylistItemUri
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.withContext
import java.io.File
import java.util.UUID

class InsufficientSpaceException(message: String) : Exception(message)

class UnsafeDestinationException(message: String) : Exception(message)

data class DownloadStatsSnapshot(
    val downloadedBytes: Long,
    val totalBytes: Long,
    val speedBps: Long,
    val state: String,
)

/**
 * Repositório e coordenador de downloads offline (Fase 0.4 Seção 4).
 *
 * Gerencia a persistência no Room, sincronização com a bridge Rust/C++,
 * verificação preventiva de armazenamento e disparo do [DownloadService].
 */
class DownloadRepository(
    private val context: Context? = null,
    private val dao: DownloadDao,
    private val bridge: NativeDownloadBridge = DownloadBridge,
    private val diskSpaceManager: DiskSpaceManager = DiskSpaceManager(),
    private val scope: CoroutineScope = CoroutineScope(Dispatchers.IO + SupervisorJob()),
    private val resolveSource: suspend (Download) -> PlaybackSource? = { it.toPlaybackSource(context) },
) {
    constructor(context: Context) : this(
        context = context,
        dao = AppDatabase.getInstance(context).downloadDao(),
        bridge = DownloadBridge,
        diskSpaceManager = DiskSpaceManager(),
    )

    companion object {
        private const val NATIVE_ENQUEUE_REJECTED = "The native download manager rejected the task"
        private const val SOURCE_NOT_FOUND = "The server of this download is no longer saved"

        fun getDefaultDownloadDir(): File {
            return try {
                val downloadsPublic = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
                File(downloadsPublic, "tucaVR")
            } catch (_: Throwable) {
                File(System.getProperty("java.io.tmpdir", "/tmp"), "tucaVR_downloads")
            }
        }
    }

    suspend fun enqueue(
        source: PlaybackSource,
        displayName: String,
        sourceSize: Long = 0L,
        customDestDir: File? = null,
    ): Result<Download> =
        withContext(Dispatchers.IO) {
            val destDir = customDestDir ?: getDefaultDownloadDir()
            if (!destDir.exists()) {
                destDir.mkdirs()
            }

            // T4.6: Verificação de espaço livre com buffer de segurança
            if (!diskSpaceManager.hasSufficientSpace(destDir, sourceSize)) {
                return@withContext Result.failure(
                    InsufficientSpaceException("Espaço insuficiente em disco para baixar $displayName"),
                )
            }

            val internalUri = source.toDownloadInternalUri(context)
            val id = UUID.randomUUID().toString()
            val destFile = File(destDir, sanitizeFilename(displayName))

            // Defesa em profundidade contra path traversal: garante que o arquivo final
            // continua sendo filho direto de destDir mesmo se sanitizeFilename regredir
            // no futuro. Normalização puramente lexical (sem tocar o disco).
            val destDirPath = destDir.toPath().toAbsolutePath().normalize()
            val destFilePath = destFile.toPath().toAbsolutePath().normalize()
            if (destFilePath.parent != destDirPath) {
                return@withContext Result.failure(
                    UnsafeDestinationException("Nome de arquivo de destino inválido para $displayName"),
                )
            }

            val download =
                Download(
                    id = id,
                    sourceUri = source.toPlaylistItemUri(),
                    sourceType = source.toSourceTypeString(),
                    destinationPath = destFile.absolutePath,
                    displayName = displayName,
                    totalBytes = sourceSize,
                    downloadedBytes = 0L,
                    state = DownloadStatus.QUEUED,
                    createdAt = System.currentTimeMillis(),
                    serverId = source.toServerIdOrNull(),
                )

            dao.upsert(download)

            // Enfileira no motor nativo
            if (bridge.nativeEnqueue(id, internalUri, destFile.absolutePath) != 0) {
                dao.updateFailed(id, NATIVE_ENQUEUE_REJECTED)
                return@withContext Result.failure(IllegalStateException(NATIVE_ENQUEUE_REJECTED))
            }

            // Acorda o ForegroundService para manter o download vivo em background
            context?.let { ctx ->
                try {
                    val serviceIntent = Intent(ctx, DownloadService::class.java)
                    ctx.startForegroundService(serviceIntent)
                } catch (_: Exception) {
                    // Pode falhar em testes unitários puros na JVM sem framework Android
                }
            }

            Result.success(download)
        }

    suspend fun pause(id: String) =
        withContext(Dispatchers.IO) {
            bridge.nativePause(id)
            dao.updateProgress(id, getDownloadedBytesOrSaved(id), DownloadStatus.PAUSED)
        }

    suspend fun resume(id: String) =
        withContext(Dispatchers.IO) {
            val download = dao.findById(id) ?: return@withContext
            val ret = bridge.nativeResume(id)
            if (ret != 0) {
                // Se o processo nativo não tinha mais a tarefa em memória, re-enfileira
                val internalUri = resolveSource(download)?.toDownloadInternalUri(context)
                if (internalUri == null) {
                    dao.updateFailed(id, SOURCE_NOT_FOUND)
                    return@withContext
                }
                if (bridge.nativeEnqueue(id, internalUri, download.destinationPath) != 0) {
                    dao.updateFailed(id, NATIVE_ENQUEUE_REJECTED)
                    return@withContext
                }
            }
            dao.updateProgress(id, download.downloadedBytes, DownloadStatus.QUEUED)

            context?.let { ctx ->
                try {
                    val serviceIntent = Intent(ctx, DownloadService::class.java)
                    ctx.startForegroundService(serviceIntent)
                } catch (_: Exception) {
                }
            }
        }

    suspend fun cancel(id: String) =
        withContext(Dispatchers.IO) {
            bridge.nativeCancel(id)
            val download = dao.findById(id)
            if (download != null) {
                val partFile = File("${download.destinationPath}.part")
                if (partFile.exists()) {
                    partFile.delete()
                }
            }
            dao.updateProgress(id, 0L, DownloadStatus.CANCELLED)
        }

    suspend fun delete(id: String) =
        withContext(Dispatchers.IO) {
            val download = dao.findById(id)
            if (download != null) {
                cancel(id)
                val file = File(download.destinationPath)
                if (file.exists()) {
                    file.delete()
                }
            }
            dao.deleteById(id)
        }

    suspend fun listAll(): List<Download> =
        withContext(Dispatchers.IO) {
            dao.listAll()
        }

    suspend fun listActive(): List<Download> =
        withContext(Dispatchers.IO) {
            dao.listActive()
        }

    suspend fun clearCompleted() =
        withContext(Dispatchers.IO) {
            dao.clearCompleted()
        }

    fun getStats(id: String): DownloadStatsSnapshot? {
        val stats = bridge.nativeGetStats(id) ?: return null
        if (stats.size < 4) return null
        val downloaded = stats[0]
        val total = stats[1]
        val speed = stats[2]
        val stateNum = stats[3]

        val stateStr =
            when (stateNum) {
                0L -> DownloadStatus.QUEUED
                1L -> DownloadStatus.DOWNLOADING
                2L -> DownloadStatus.PAUSED
                3L -> DownloadStatus.COMPLETED
                4L -> DownloadStatus.FAILED
                5L -> DownloadStatus.CANCELLED
                else -> DownloadStatus.FAILED
            }

        return DownloadStatsSnapshot(downloaded, total, speed, stateStr)
    }

    /**
     * Sincroniza o progresso em tempo real das tarefas ativas com o banco Room.
     * Retorna `true` enquanto houver tarefas em andamento.
     */
    suspend fun syncActiveDownloads(): Boolean =
        withContext(Dispatchers.IO) {
            val active = dao.listActive()
            if (active.isEmpty()) return@withContext false

            var hasRunning = false
            for (task in active) {
                val live = getStats(task.id)
                if (live != null) {
                    if (live.state == DownloadStatus.COMPLETED) {
                        dao.updateCompleted(task.id, System.currentTimeMillis())
                    } else if (live.state == DownloadStatus.FAILED) {
                        dao.updateFailed(task.id, "Falha durante o download")
                    } else {
                        dao.updateProgress(task.id, live.downloadedBytes, live.state)
                        if (live.state == DownloadStatus.DOWNLOADING || live.state == DownloadStatus.QUEUED) {
                            hasRunning = true
                        }
                    }
                } else {
                    // Sem stats da lib nativa (ex.: app reiniciou)
                    if (task.state == DownloadStatus.DOWNLOADING) {
                        dao.updateProgress(task.id, task.downloadedBytes, DownloadStatus.PAUSED)
                    }
                }
            }
            hasRunning
        }

    private suspend fun getDownloadedBytesOrSaved(id: String): Long {
        return getStats(id)?.downloadedBytes ?: dao.findById(id)?.downloadedBytes ?: 0L
    }

    private fun sanitizeFilename(name: String): String {
        val cleaned = name.replace(Regex("[/\\\\?%*:|\"<>]"), "_").trim()
        // As barras já são neutralizadas acima, mas um displayName igual a
        // exatamente "." ou ".." não contém nenhum caractere do regex e
        // resolveria, via File(destDir, cleaned), para o próprio destDir ou
        // para o diretório pai dele.
        return if (cleaned.isEmpty() || cleaned == "." || cleaned == "..") {
            "download_${UUID.randomUUID()}"
        } else {
            cleaned
        }
    }
}

private suspend fun Download.toPlaybackSource(context: Context?): PlaybackSource? {
    val item =
        PlaylistItem(
            id = id,
            playlistId = "",
            mediaUri = sourceUri,
            title = displayName,
            durationMs = 0L,
            position = 0,
            sourceType = sourceType,
        )
    return item.toPlaybackSource(
        smbCredentials = context?.let { SmbCredentialStore.getInstance(it) },
        ftpCredentials = context?.let { FtpCredentialStore.getInstance(it) },
        sftpCredentials = context?.let { SftpCredentialStore.getInstance(it) },
        savedServerDao = context?.let { AppDatabase.getInstance(it).savedServerDao() },
    )
}

/**
 * Converte um [PlaybackSource] na URI interna utilizada pelos protocolos em Rust.
 * It holds the credentials in plain text, so it must never be stored or logged.
 */
fun PlaybackSource.toDownloadInternalUri(context: Context? = null): String {
    val sep = '\u0000'
    return when (this) {
        is PlaybackSource.Http -> url
        is PlaybackSource.Smb -> {
            "smb://${server.host}:${server.port}$sep${server.share}$sep${path.removePrefix(
                "/",
            )}$sep${server.username}$sep${server.password}$sep${server.domain}"
        }
        is PlaybackSource.Ftp -> {
            "ftp://${server.host}:${server.port}$sep${path.removePrefix("/")}$sep${server.username}$sep${server.password}"
        }
        is PlaybackSource.Sftp -> {
            "sftp://${server.host}:${server.port}$sep${path.removePrefix(
                "/",
            )}$sep${server.username}$sep${server.password}$sep${server.privateKey ?: ""}$sep${server.hostKeyFingerprint ?: ""}"
        }
        is PlaybackSource.Nfs -> {
            "nfs://${server.host}:${server.port}$sep${server.path}$sep${path.removePrefix("/")}${sep}3"
        }
        is PlaybackSource.Webdav -> {
            val pass =
                if (context != null) {
                    try {
                        com.tucavr.network.ServerCredentialStore.getInstance(context).getPassword(server.id)
                    } catch (_: Exception) {
                        ""
                    }
                } else {
                    ""
                }
            var useHttps = "0"
            var acceptInvalidCerts = "0"
            if (!server.extraJson.isNullOrEmpty()) {
                val raw = server.extraJson
                if (raw.contains("\"useHttps\":true") || raw.contains("\"useHttps\": true")) useHttps = "1"
                if (raw.contains("\"acceptInvalidCerts\":true") || raw.contains("\"acceptInvalidCerts\": true")) acceptInvalidCerts = "1"
                try {
                    val json = org.json.JSONObject(raw)
                    if (json.optBoolean("useHttps", false)) useHttps = "1"
                    if (json.optBoolean("acceptInvalidCerts", false)) acceptInvalidCerts = "1"
                } catch (_: Throwable) {
                }
            }
            "webdav://${server.host}:${server.port}$sep${server.path}$sep${path.removePrefix(
                "/",
            )}$sep${server.username}$sep$pass$sep$useHttps$sep$acceptInvalidCerts"
        }
        is PlaybackSource.Dlna -> url
        is PlaybackSource.LocalFile -> path
    }
}

fun PlaybackSource.toSourceTypeString(): String {
    return when (this) {
        is PlaybackSource.Http -> "HTTP"
        is PlaybackSource.Smb -> "SMB"
        is PlaybackSource.Ftp -> "FTP"
        is PlaybackSource.Sftp -> "SFTP"
        is PlaybackSource.Nfs -> "NFS"
        is PlaybackSource.Webdav -> "WEBDAV"
        is PlaybackSource.Dlna -> "DLNA"
        is PlaybackSource.LocalFile -> "LOCAL"
    }
}

/**
 * ID do [com.tucavr.network.SavedServer]/servidor salvo de origem, quando o [PlaybackSource]
 * vier de um protocolo de rede — usado para linkar o [Download] à sua origem (Fase 0.4 T4.7).
 * `null` para fontes sem servidor (HTTP direto, arquivo local).
 */
fun PlaybackSource.toServerIdOrNull(): String? {
    return when (this) {
        is PlaybackSource.Smb -> server.id
        is PlaybackSource.Ftp -> server.id
        is PlaybackSource.Sftp -> server.id
        is PlaybackSource.Nfs -> server.id
        is PlaybackSource.Dlna -> server.id
        is PlaybackSource.Webdav -> server.id
        is PlaybackSource.Http -> null
        is PlaybackSource.LocalFile -> null
    }
}
