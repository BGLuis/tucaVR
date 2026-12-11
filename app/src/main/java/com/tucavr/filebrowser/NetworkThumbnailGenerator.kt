package com.tucavr.filebrowser

import android.content.Context
import android.graphics.Bitmap
import android.util.LruCache
import com.tucavr.VRActivity
import com.tucavr.navigation.PlaybackSource
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.isActive
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.withContext
import java.io.File
import java.nio.ByteBuffer
import kotlin.coroutines.coroutineContext

// Contraparte de rede do ThumbnailGenerator local (ver esse arquivo para o
// raciocinio do cache em disco). A geracao em si e feita do lado Rust
// (core::thumbnail::open_session/decode_session, chamadas via native*ThumbnailOpen
// -- ver vr_player_app.cpp) porque so o Rust tem acesso ao Demuxer
// SMB/FTP/SFTP; este objeto so cuida de cache em disco + conversao RGBA -> Bitmap.
object NetworkThumbnailGenerator {
    const val THUMB_WIDTH = 512
    const val THUMB_HEIGHT = 288
    private const val CACHE_DIR_NAME = "network_thumbnails_v2"
    private val diskLimit = DiskCacheLimit(64L * 1024 * 1024)
    private const val UNKNOWN_DIMENSIONS_WIDTH = 7680
    private const val UNKNOWN_DIMENSIONS_HEIGHT = 4320

    // Trabalho 1: Gate adaptativo de orçamento de memória para limitar a concorrência
    // e impedir OOM em pastas contendo múltiplos vídeos 8K.
    internal val budgetGate = MemoryBudgetGate()

    // Limits concurrent remote open sessions waiting for memory budget.
    private val openGate = Semaphore(4)

    // Selects the budget cost from the probed dimensions; unknown dimensions are budgeted as 8K,
    // never as the 1080p fallback of calculateCostBytes, because under-reserving is what caused the OOM.
    internal fun costBytesForProbedDimensions(
        width: Int,
        height: Int,
    ): Long =
        if (width > 0 && height > 0) {
            MemoryBudgetGate.calculateCostBytes(width, height)
        } else {
            MemoryBudgetGate.calculateCostBytes(UNKNOWN_DIMENSIONS_WIDTH, UNKNOWN_DIMENSIONS_HEIGHT)
        }

    suspend fun getThumbnail(
        context: Context,
        activity: VRActivity,
        source: PlaybackSource,
    ): Bitmap? {
        val key = cacheKeyFor(source)
        return ThumbnailCache.load("net:$key") {
            withContext(Dispatchers.IO) {
                val cacheFile = File(File(context.cacheDir, CACHE_DIR_NAME), "$key.jpg")
                ThumbnailCache.readJpeg(cacheFile, diskLimit)?.let { return@withContext Produced.Value(it) }

                if (!coroutineContext.isActive) return@withContext Produced.Unavailable

                val probed =
                    NativeCancellation.run(activity::nativeCancelThumbnailGeneration) { cancelToken ->
                        openProbeAndDecode(context, activity, source, cancelToken)
                    }
                val rgba =
                    when (probed) {
                        is Produced.Value -> probed.value
                        Produced.Missing -> return@withContext Produced.Missing
                        Produced.Unavailable -> return@withContext Produced.Unavailable
                    }

                val bitmap =
                    Bitmap.createBitmap(THUMB_WIDTH, THUMB_HEIGHT, Bitmap.Config.ARGB_8888).apply {
                        copyPixelsFromBuffer(ByteBuffer.wrap(rgba))
                    }
                ThumbnailCache.writeJpeg(bitmap, cacheFile, diskLimit)
                Produced.Value(bitmap)
            }
        }
    }

    // One remote open yields dimensions + metadata + frame; the budget is taken from the real
    // dimensions before decoding. A failed probe returns no frame instead of decoding blind.
    // Only a file that opened without a video track (audio) is Missing. A failed open or decode is
    // a connection, auth or timeout failure as often as a bad file, since the decode still reads
    // packets from the server, so it is retried on the next bind.
    private suspend fun openProbeAndDecode(
        context: Context,
        activity: VRActivity,
        source: PlaybackSource,
        cancelToken: Long,
    ): Produced<ByteArray> {
        openGate.acquire()
        var openPermitHeld = true
        val releaseOpenPermit = {
            if (openPermitHeld) {
                openPermitHeld = false
                openGate.release()
            }
        }
        var handle = 0L
        try {
            handle = openSession(activity, source, cancelToken)
            if (handle == 0L) return Produced.Unavailable

            val metadata = MediaMetadataReader.parse(activity.nativeThumbnailSessionMetadata(handle)) ?: return Produced.Unavailable
            MediaMetadataReader.cacheSummary(context, source, metadata)
            val video = metadata.videoTracks.firstOrNull() ?: return Produced.Missing

            if (!coroutineContext.isActive) return Produced.Unavailable

            val rgba =
                budgetGate.withBudget(costBytesForProbedDimensions(video.width, video.height)) {
                    releaseOpenPermit()
                    if (!coroutineContext.isActive) return@withBudget null
                    activity.nativeThumbnailSessionDecode(handle, THUMB_WIDTH, THUMB_HEIGHT)
                }
            // The decoded frame can reveal a stereo layout that metadata, filename and aspect ratio
            // did not; the session's metadata then carries it (core::thumbnail::decode_session).
            if (rgba != null) {
                MediaMetadataReader.parse(activity.nativeThumbnailSessionMetadata(handle))
                    ?.takeIf { it.format3dIndex != metadata.format3dIndex || it.detectionConfidence != metadata.detectionConfidence }
                    ?.let { MediaMetadataReader.cacheSummary(context, source, it) }
            }
            return if (rgba != null) Produced.Value(rgba) else Produced.Unavailable
        } finally {
            releaseOpenPermit()
            if (handle != 0L) activity.nativeThumbnailSessionClose(handle)
        }
    }

    // Blocking call (network + container probe): only from Dispatchers.IO. Returns 0 on failure.
    private fun openSession(
        activity: VRActivity,
        source: PlaybackSource,
        cancelToken: Long,
    ): Long {
        return when (source) {
            is PlaybackSource.Smb ->
                activity.nativeSmbThumbnailOpen(
                    source.server.host,
                    source.server.port,
                    source.server.username,
                    source.server.password,
                    source.server.domain,
                    source.server.share,
                    source.path,
                    cancelToken,
                )
            is PlaybackSource.Ftp ->
                activity.nativeFtpThumbnailOpen(
                    source.server.host,
                    source.server.port,
                    source.server.username,
                    source.server.password,
                    source.path,
                    cancelToken,
                )
            is PlaybackSource.Sftp ->
                activity.nativeSftpThumbnailOpen(
                    source.server.host,
                    source.server.port,
                    source.server.username,
                    source.server.password,
                    source.server.privateKey ?: "",
                    source.server.hostKeyFingerprint ?: "",
                    source.path,
                    cancelToken,
                )
            is PlaybackSource.Nfs ->
                activity.nativeNfsThumbnailOpen(
                    source.server.host,
                    source.server.port,
                    source.server.path,
                    source.path,
                    3,
                    cancelToken,
                )
            is PlaybackSource.Webdav -> {
                val password = com.tucavr.network.ServerCredentialStore.getInstance(activity).getPassword(source.server.id)
                var useHttps = false
                var acceptInvalidCerts = false
                if (!source.server.extraJson.isNullOrEmpty()) {
                    try {
                        val json = org.json.JSONObject(source.server.extraJson)
                        useHttps = json.optBoolean("useHttps", false)
                        acceptInvalidCerts = json.optBoolean("acceptInvalidCerts", false)
                    } catch (_: Exception) {
                    }
                }
                activity.nativeWebdavThumbnailOpen(
                    source.server.host,
                    source.server.port,
                    source.server.path,
                    source.path,
                    source.server.username,
                    password,
                    useHttps,
                    acceptInvalidCerts,
                    cancelToken,
                )
            }
            is PlaybackSource.LocalFile, is PlaybackSource.Http, is PlaybackSource.Dlna -> 0L
        }
    }

    // Extraida como funcao pura testavel na JVM, mesmo padrao de
    // ThumbnailGenerator.cacheKeyFor (ver ThumbnailGeneratorCacheKeyTest).
    // sizeBytes entra na chave pelo mesmo motivo do lado local: um arquivo
    // trocado no mesmo path nao deve reusar uma miniatura obsoleta. Nao ha
    // um lastModified confiavel na listagem de rede (SMB/FTP/SFTP so
    // devolvem nome/tipo/tamanho -- ver loadNetworkDirectory), entao
    // tamanho e a unica pista de "arquivo mudou" disponivel aqui.
    // Delega a formula pra CacheKeys.forSource (compartilhada com os caches Room, ver
    // CacheKeys.kt), mas continua so aceitando os tipos com geracao de thumbnail suportada
    // (Smb/Ftp/Sftp/Dlna/Nfs/Webdav) -- callers (getScrubStrip) dependem desse throw pra tratar os
    // demais tipos como "sem thumbnail de rede" via runCatching { }.getOrNull().
    internal fun cacheKeyFor(source: PlaybackSource): String {
        return when (source) {
            is PlaybackSource.Smb, is PlaybackSource.Ftp, is PlaybackSource.Sftp,
            is PlaybackSource.Dlna, is PlaybackSource.Nfs, is PlaybackSource.Webdav,
            ->
                CacheKeys.forSource(source)
            is PlaybackSource.LocalFile, is PlaybackSource.Http ->
                throw IllegalArgumentException("NetworkThumbnailGenerator nao suporta ${source::class.simpleName}")
        }
    }

    // --- Preview de arrasto no seekbar (T-seek-ux) ---
    //
    // Trilha esparsa de miniaturas BEM menores que THUMB_WIDTH/HEIGHT acima
    // (80x45 em vez de 256x144) — um preview de arrasto fica na tela por
    // milissegundos, nao precisa da mesma resolucao da miniatura "hero" da
    // listagem, e o tamanho em disco escala linear com resolucao x numero
    // de frames (a cada SCRUB_INTERVAL_SECONDS): num filme de 2h a 15s de
    // intervalo isso já são ~480 frames — em 256x144 seriam ~70MB de cache
    // POR VIDEO, inviavel; em 80x45 fica ~7MB, razoavel.
    //
    // Guardado como UM blob RGBA cru concatenado (sem compressao JPEG por
    // frame) — mais simples que gerenciar N arquivos, e o Rust ja entrega
    // RGBA puro, entao nao ha decode/encode extra em nenhuma ponta; so
    // corta um Bitmap sob demanda (bitmapAt) na hora de exibir.
    private const val SCRUB_WIDTH = 80
    private const val SCRUB_HEIGHT = 45
    private const val SCRUB_INTERVAL_SECONDS = 15f
    private const val SCRUB_CACHE_DIR_NAME = "network_scrub_strips"

    // A 2 h video at 80x45 every 15 s is about 7 MB, so this keeps the strips of ~18 videos.
    private val scrubDiskLimit = DiskCacheLimit(128L * 1024 * 1024)

    // Cache em memoria dimensionado por bytes (64 MiB) para evitar vazamento
    // em sessões longas, com evicção automática LRU.
    private val scrubMemoryCache =
        object : LruCache<String, ScrubStrip>(64 * 1024 * 1024) {
            override fun sizeOf(
                key: String,
                value: ScrubStrip,
            ): Int = value.byteCount
        }

    /**
     * Gera (ou reaproveita do cache) a trilha de preview de arrasto pra
     * ESTE video. So SMB/SFTP tem geracao de thumbnail hoje (mesma
     * limitacao de [getThumbnail] acima — FTP/HTTPS/local nao passam por
     * aqui, ver [generateScrubRgba]). Chamada BLOQUEANTE na primeira vez
     * (rede + N decodes sincronos do lado Rust) — SEMPRE de
     * `Dispatchers.IO`; chamadas seguintes pro MESMO video (cache hit, em
     * memoria ou disco) retornam rapido.
     */
    suspend fun getScrubStrip(
        context: Context,
        activity: VRActivity,
        source: PlaybackSource,
    ): ScrubStrip? {
        val key = runCatching { cacheKeyFor(source) }.getOrNull() ?: return null
        scrubMemoryCache.get(key)?.let { return it }

        return withContext(Dispatchers.IO) {
            val cacheFile = scrubCacheFileFor(context, key)
            val cachedRgba = if (cacheFile.exists()) runCatching { cacheFile.readBytes() }.getOrNull() else null
            if (cachedRgba != null) scrubDiskLimit.recordHit(cacheFile)
            val rgba = cachedRgba ?: generateScrubRgba(activity, source)?.also { writeScrubCache(it, cacheFile) }
            val strip = rgba?.let { ScrubStrip(it, SCRUB_WIDTH, SCRUB_HEIGHT, SCRUB_INTERVAL_SECONDS) } ?: return@withContext null
            scrubMemoryCache.put(key, strip)
            strip
        }
    }

    private fun generateScrubRgba(
        activity: VRActivity,
        source: PlaybackSource,
    ): ByteArray? {
        return when (source) {
            is PlaybackSource.Smb ->
                activity.nativeSmbGenerateThumbnailStrip(
                    source.server.host, source.server.port, source.server.username, source.server.password,
                    source.server.domain, source.server.share, source.path,
                    SCRUB_INTERVAL_SECONDS, SCRUB_WIDTH, SCRUB_HEIGHT,
                )
            is PlaybackSource.Sftp ->
                activity.nativeSftpGenerateThumbnailStrip(
                    source.server.host, source.server.port, source.server.username, source.server.password,
                    source.server.privateKey ?: "", source.server.hostKeyFingerprint ?: "", source.path,
                    SCRUB_INTERVAL_SECONDS, SCRUB_WIDTH, SCRUB_HEIGHT,
                )
            is PlaybackSource.Ftp,
            is PlaybackSource.LocalFile,
            is PlaybackSource.Http,
            is PlaybackSource.Nfs,
            is PlaybackSource.Dlna,
            is PlaybackSource.Webdav,
            -> null
        }
    }

    // Best-effort, like the thumbnail cache: a failed write only means regenerating next time.
    private fun writeScrubCache(
        rgba: ByteArray,
        cacheFile: File,
    ) {
        if (CacheFiles.writeAtomically(cacheFile) {
                it.write(rgba)
                true
            }
        ) {
            scrubDiskLimit.recordWrite(cacheFile)
        }
    }

    internal fun trimMemory(retainedFraction: Float) = scrubMemoryCache.trimToFraction(retainedFraction)

    private fun scrubCacheFileFor(
        context: Context,
        key: String,
    ): File {
        val cacheDir = File(context.cacheDir, SCRUB_CACHE_DIR_NAME)
        return File(cacheDir, "$key.rgba")
    }
}

/**
 * Trilha de frames RGBA de mesma resolucao, concatenados — ver
 * [NetworkThumbnailGenerator.getScrubStrip]. A posicao do frame `i` e
 * sempre `(i + 1) * intervalSeconds` (mesma convencao do lado Rust,
 * `core::thumbnail::generate_strip`).
 */
class ScrubStrip(private val rgba: ByteArray, val frameWidth: Int, val frameHeight: Int, val intervalSeconds: Float) {
    private val frameBytes = frameWidth * frameHeight * 4
    val count: Int get() = if (frameBytes == 0) 0 else rgba.size / frameBytes
    val byteCount: Int get() = rgba.size

    /** Frame mais proximo de `positionSeconds`, ou null se a trilha estiver vazia. */
    fun bitmapAt(positionSeconds: Float): Bitmap? {
        if (count == 0) return null
        val index = (positionSeconds / intervalSeconds).toInt().coerceIn(0, count - 1)
        val start = index * frameBytes
        return Bitmap.createBitmap(frameWidth, frameHeight, Bitmap.Config.ARGB_8888).apply {
            copyPixelsFromBuffer(ByteBuffer.wrap(rgba, start, frameBytes))
        }
    }

    /** Bytes RGBA crus do frame mais proximo de `positionSeconds`, sem passar por Bitmap
     * (ver VRActivity.nativeUpdateScrubOverlay). Null se a trilha estiver vazia. */
    fun rgbaAt(positionSeconds: Float): ByteArray? {
        if (count == 0) return null
        val index = (positionSeconds / intervalSeconds).toInt().coerceIn(0, count - 1)
        val start = index * frameBytes
        return rgba.copyOfRange(start, start + frameBytes)
    }
}
