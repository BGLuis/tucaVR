package com.tucavr.filebrowser

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.util.LruCache
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import java.io.File

/**
 * In-memory layer shared by the local, network and DLNA thumbnail generators: decoded bitmaps
 * by cache key, one decode per key at a time, and a short memory of keys that produced nothing.
 * Keys are namespaced per generator ("local:", "net:", "dlna:").
 */
object ThumbnailCache {
    private const val MEMORY_CACHE_BYTES = 32 * 1024 * 1024
    private const val NEGATIVE_TTL_MS = 5 * 60 * 1000L
    private const val MAX_NEGATIVE_ENTRIES = 512
    private const val JPEG_QUALITY = 85

    private val bitmaps =
        object : LruCache<String, Bitmap>(MEMORY_CACHE_BYTES) {
            override fun sizeOf(
                key: String,
                value: Bitmap,
            ): Int = value.byteCount
        }

    private val loader =
        CoalescingLoader<Bitmap>(
            scope = CoroutineScope(SupervisorJob() + Dispatchers.IO),
            memoryGet = { bitmaps.get(it) },
            memoryPut = { key, bitmap -> bitmaps.put(key, bitmap) },
            negativeTtlMs = NEGATIVE_TTL_MS,
            maxNegativeEntries = MAX_NEGATIVE_ENTRIES,
        )

    suspend fun load(
        key: String,
        produce: suspend () -> Bitmap?,
    ): Bitmap? = loader.load(key, produce)

    // Thumbnails are stored as JPEG, which has no alpha: RGB_565 halves the memory of a hit.
    fun readJpeg(file: File): Bitmap? {
        if (!file.exists()) return null
        val options = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.RGB_565 }
        return BitmapFactory.decodeFile(file.absolutePath, options)
    }

    // Best-effort: on failure the caller still has the bitmap and regenerates it next time.
    fun writeJpeg(
        bitmap: Bitmap,
        file: File,
    ): Boolean = CacheFiles.writeAtomically(file) { bitmap.compress(Bitmap.CompressFormat.JPEG, JPEG_QUALITY, it) }
}
