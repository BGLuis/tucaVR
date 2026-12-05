package com.tucavr.filebrowser

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.withContext
import java.io.File

data class FolderSummary(
    val totalItems: Int,
    val videoCount: Int,
    val audioCount: Int,
    val imageCount: Int,
    val previewEntries: List<MediaEntry>,
    val available3DFormats: Set<Format3DType>,
    /**
     * true se houver algum arquivo de mídia reproduzível nos filhos IMEDIATOS desta pasta
     * OU nos filhos de suas subpastas (2 níveis) — usado por [MediaFilterEngine] pra podar
     * pastas vazias sempre, não só quando o campo `totalItems`/filtro ativo indicam pasta
     * vazia no nível imediato (uma pasta pode ter 0 arquivos direto mas ter mídia dentro de
     * uma subpasta).
     */
    val hasPlayableMediaWithinDepth: Boolean,
) {
    val firstVideo: MediaEntry? get() = previewEntries.firstOrNull { it.type == MediaType.VIDEO }
}

/**
 * Gera estatísticas detalhadas e mosaicos visuais (colagens de até 4 miniaturas)
 * para pastas da biblioteca.
 */
object FolderPreviewGenerator {
    private const val PREVIEW_LIMIT = 4
    private const val MOSAIC_CACHE_DIR_NAME = "folder_mosaics"
    private val mosaicDiskLimit = DiskCacheLimit(16L * 1024 * 1024)

    // Caches limitados para evitar vazamento de memória nativa com bitmaps de mosaicos
    private val summaryCache = android.util.LruCache<String, FolderSummary>(200)
    private val mosaicCache =
        object : android.util.LruCache<String, Bitmap>(32 * 1024 * 1024) { // 32 MiB
            override fun sizeOf(
                key: String,
                value: Bitmap,
            ): Int = value.byteCount
        }

    suspend fun getSummary(dirPath: String): FolderSummary? =
        withContext(Dispatchers.IO) {
            summaryCache.get(dirPath)?.let { return@withContext it }

            val dir = File(dirPath)
            if (!dir.exists() || !dir.isDirectory) return@withContext null

            val children = dir.listFiles() ?: return@withContext null

            var videoCount = 0
            var audioCount = 0
            var imageCount = 0
            val previewCandidates = mutableListOf<MediaEntry>()
            val formats3D = mutableSetOf<Format3DType>()

            for (file in children) {
                if (file.name.startsWith(".")) continue
                val ext = file.extension
                val type = mediaTypeForExtension(ext)
                when (type) {
                    MediaType.VIDEO -> {
                        videoCount++
                        val f3d = MediaFilterEngine.detectFormat3DFromFilename(file.name)
                        formats3D.add(f3d)
                        if (previewCandidates.count { it.type == MediaType.VIDEO } < PREVIEW_LIMIT) {
                            previewCandidates.add(
                                MediaEntry(
                                    name = file.name,
                                    path = file.absolutePath,
                                    sizeBytes = file.length(),
                                    lastModified = file.lastModified(),
                                    type = MediaType.VIDEO,
                                    format3DHint = f3d,
                                ),
                            )
                        }
                    }
                    MediaType.AUDIO -> audioCount++
                    MediaType.IMAGE -> {
                        imageCount++
                        if (previewCandidates.count { it.type == MediaType.IMAGE } < PREVIEW_LIMIT) {
                            previewCandidates.add(
                                MediaEntry(
                                    name = file.name,
                                    path = file.absolutePath,
                                    sizeBytes = file.length(),
                                    lastModified = file.lastModified(),
                                    type = MediaType.IMAGE,
                                ),
                            )
                        }
                    }
                    MediaType.DIRECTORY, null -> {}
                }
            }

            val hasImmediateMedia = videoCount > 0 || audioCount > 0 || imageCount > 0
            val hasPlayableMediaWithinDepth =
                hasImmediateMedia ||
                    children.any { child ->
                        child.isDirectory && !child.name.startsWith(".") && hasMediaWithin(child, levelsRemaining = 0)
                    }

            val summary =
                FolderSummary(
                    totalItems = children.size,
                    videoCount = videoCount,
                    audioCount = audioCount,
                    imageCount = imageCount,
                    previewEntries = selectPreviewEntries(previewCandidates),
                    available3DFormats = formats3D,
                    hasPlayableMediaWithinDepth = hasPlayableMediaWithinDepth,
                )

            summaryCache.put(dirPath, summary)
            summary
        }

    internal fun selectPreviewEntries(
        candidates: List<MediaEntry>,
        limit: Int = PREVIEW_LIMIT,
    ): List<MediaEntry> = (candidates.filter { it.type == MediaType.VIDEO } + candidates.filter { it.type == MediaType.IMAGE }).take(limit)

    // `levelsRemaining` = quantas subpastas ainda podem ser descidas a partir de `dir`.
    // Chamada com 0 a partir de getSummary (dir já é uma subpasta de 1 nível abaixo da
    // pasta cujo resumo está sendo calculado) -- dá o total de 2 níveis pedido: filhos
    // diretos (já contados em videoCount/audioCount/imageCount) + filhos das subpastas.
    // Early-exit no primeiro arquivo de mídia encontrado.
    private fun hasMediaWithin(
        dir: File,
        levelsRemaining: Int,
    ): Boolean {
        val children = dir.listFiles() ?: return false
        for (file in children) {
            if (file.name.startsWith(".")) continue
            if (file.isDirectory) {
                if (levelsRemaining > 0 && hasMediaWithin(file, levelsRemaining - 1)) return true
            } else if (mediaTypeForExtension(file.extension) != null) {
                return true
            }
        }
        return false
    }

    /**
     * Retorna o mosaico (até 4 thumbnails em grade 2x2) para a pasta especificada.
     */
    suspend fun getFolderMosaic(
        context: Context,
        dirPath: String,
        thumbnailLoader: (suspend (MediaEntry) -> Bitmap?)? = null,
    ): Bitmap? =
        withContext(Dispatchers.IO) {
            mosaicCache.get(dirPath)?.let { return@withContext it }

            val summary = getSummary(dirPath) ?: return@withContext null
            if (summary.previewEntries.isEmpty()) return@withContext null

            val diskFile = File(File(context.cacheDir, MOSAIC_CACHE_DIR_NAME), "${mosaicCacheKey(dirPath, summary.previewEntries)}.jpg")
            ThumbnailCache.readJpeg(diskFile, mosaicDiskLimit)?.let {
                mosaicCache.put(dirPath, it)
                return@withContext it
            }

            val loadedBitmaps =
                loadTiles(summary.previewEntries) { entry ->
                    if (thumbnailLoader != null) {
                        thumbnailLoader(entry)
                    } else {
                        ThumbnailGenerator.getThumbnail(context, entry)
                    }
                }

            if (loadedBitmaps.isEmpty()) return@withContext null

            val mosaic = createFolderMosaic(loadedBitmaps)
            if (mosaic != null) {
                mosaicCache.put(dirPath, mosaic)
                // A tile that failed would otherwise stay missing on disk until the folder changes.
                if (loadedBitmaps.size == summary.previewEntries.size) {
                    ThumbnailCache.writeJpeg(mosaic, diskFile, mosaicDiskLimit)
                }
            }
            mosaic
        }

    internal suspend fun <T : Any> loadTiles(
        entries: List<MediaEntry>,
        load: suspend (MediaEntry) -> T?,
    ): List<T> = coroutineScope { entries.map { async { load(it) } }.awaitAll().filterNotNull() }

    // The tiles' own keys carry size and mtime, so a changed, added or removed preview file
    // changes the mosaic key instead of serving the old collage.
    internal fun mosaicCacheKey(
        dirPath: String,
        previewEntries: List<MediaEntry>,
    ): String = CacheKeys.sha256(previewEntries.joinToString("|", prefix = "$dirPath|") { CacheKeys.forLocalEntry(it) })

    /**
     * Compõe uma colagem de até 4 bitmaps em resolução 512x288.
     */
    fun createFolderMosaic(
        bitmaps: List<Bitmap>,
        width: Int = 512,
        height: Int = 288,
    ): Bitmap? {
        if (bitmaps.isEmpty()) return null

        val result = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(result)
        val paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
        val dividerPaint =
            Paint().apply {
                color = Color.parseColor("#121214")
                style = Paint.Style.STROKE
                strokeWidth = 3f
            }

        when (bitmaps.size) {
            1 -> {
                // 1 único vídeo: ocupa toda a área 512x288
                val src = Rect(0, 0, bitmaps[0].width, bitmaps[0].height)
                val dst = Rect(0, 0, width, height)
                canvas.drawBitmap(bitmaps[0], src, dst, paint)
            }
            2 -> {
                // 2 vídeos: divisão vertical (duas colunas 256x288)
                val midX = width / 2
                val src0 = cropCenterRect(bitmaps[0].width, bitmaps[0].height, midX, height)
                val dst0 = Rect(0, 0, midX, height)
                canvas.drawBitmap(bitmaps[0], src0, dst0, paint)

                val src1 = cropCenterRect(bitmaps[1].width, bitmaps[1].height, width - midX, height)
                val dst1 = Rect(midX, 0, width, height)
                canvas.drawBitmap(bitmaps[1], src1, dst1, paint)

                canvas.drawLine(midX.toFloat(), 0f, midX.toFloat(), height.toFloat(), dividerPaint)
            }
            3 -> {
                // 3 vídeos: 2 quadrantes em cima (256x144 cada) e 1 faixa embaixo (512x144)
                val midX = width / 2
                val midY = height / 2

                // Top-Left
                val src0 = cropCenterRect(bitmaps[0].width, bitmaps[0].height, midX, midY)
                val dst0 = Rect(0, 0, midX, midY)
                canvas.drawBitmap(bitmaps[0], src0, dst0, paint)

                // Top-Right
                val src1 = cropCenterRect(bitmaps[1].width, bitmaps[1].height, width - midX, midY)
                val dst1 = Rect(midX, 0, width, midY)
                canvas.drawBitmap(bitmaps[1], src1, dst1, paint)

                // Bottom
                val src2 = cropCenterRect(bitmaps[2].width, bitmaps[2].height, width, height - midY)
                val dst2 = Rect(0, midY, width, height)
                canvas.drawBitmap(bitmaps[2], src2, dst2, paint)

                canvas.drawLine(midX.toFloat(), 0f, midX.toFloat(), midY.toFloat(), dividerPaint)
                canvas.drawLine(0f, midY.toFloat(), width.toFloat(), midY.toFloat(), dividerPaint)
            }
            else -> {
                // 4 ou mais vídeos: matriz 2x2 clássica
                val midX = width / 2
                val midY = height / 2

                // Quadrante 1 (Top-Left)
                val src0 = cropCenterRect(bitmaps[0].width, bitmaps[0].height, midX, midY)
                val dst0 = Rect(0, 0, midX, midY)
                canvas.drawBitmap(bitmaps[0], src0, dst0, paint)

                // Quadrante 2 (Top-Right)
                val src1 = cropCenterRect(bitmaps[1].width, bitmaps[1].height, width - midX, midY)
                val dst1 = Rect(midX, 0, width, midY)
                canvas.drawBitmap(bitmaps[1], src1, dst1, paint)

                // Quadrante 3 (Bottom-Left)
                val src2 = cropCenterRect(bitmaps[2].width, bitmaps[2].height, midX, height - midY)
                val dst2 = Rect(0, midY, midX, height)
                canvas.drawBitmap(bitmaps[2], src2, dst2, paint)

                // Quadrante 4 (Bottom-Right)
                val src3 = cropCenterRect(bitmaps[3].width, bitmaps[3].height, width - midX, height - midY)
                val dst3 = Rect(midX, midY, width, height)
                canvas.drawBitmap(bitmaps[3], src3, dst3, paint)

                canvas.drawLine(midX.toFloat(), 0f, midX.toFloat(), height.toFloat(), dividerPaint)
                canvas.drawLine(0f, midY.toFloat(), width.toFloat(), midY.toFloat(), dividerPaint)
            }
        }

        return result
    }

    private fun cropCenterRect(
        srcWidth: Int,
        srcHeight: Int,
        targetWidth: Int,
        targetHeight: Int,
    ): Rect {
        val targetAspect = targetWidth.toFloat() / targetHeight.toFloat()
        val srcAspect = srcWidth.toFloat() / srcHeight.toFloat()

        return if (srcAspect > targetAspect) {
            val cropWidth = (srcHeight * targetAspect).toInt()
            val left = (srcWidth - cropWidth) / 2
            Rect(left, 0, left + cropWidth, srcHeight)
        } else {
            val cropHeight = (srcWidth / targetAspect).toInt()
            val top = (srcHeight - cropHeight) / 2
            Rect(0, top, srcWidth, top + cropHeight)
        }
    }

    internal fun trimMemory(retainedFraction: Float) = mosaicCache.trimToFraction(retainedFraction)

    fun clearCache() {
        summaryCache.evictAll()
        mosaicCache.evictAll()
    }
}
