package com.tucavr.filebrowser

import android.content.ComponentCallbacks2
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

    internal suspend fun load(
        key: String,
        produce: suspend () -> Produced<Bitmap>,
    ): Bitmap? = loader.load(key, produce)

    // Thumbnails are stored as JPEG, which has no alpha: RGB_565 halves the memory of a hit.
    fun readJpeg(
        file: File,
        limit: DiskCacheLimit,
    ): Bitmap? {
        if (!file.exists()) return null
        val options = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.RGB_565 }
        return BitmapFactory.decodeFile(file.absolutePath, options)?.also { limit.recordHit(file) }
    }

    // Best-effort: on failure the caller still has the bitmap and regenerates it next time.
    fun writeJpeg(
        bitmap: Bitmap,
        file: File,
        limit: DiskCacheLimit,
    ) {
        if (CacheFiles.writeAtomically(file) { bitmap.compress(Bitmap.CompressFormat.JPEG, JPEG_QUALITY, it) }) {
            limit.recordWrite(file)
        }
    }

    /** Called from [com.tucavr.VRActivity.onTrimMemory]; empties or halves every thumbnail RAM cache. */
    fun onTrimMemory(level: Int) {
        val retained = retainedFractionFor(level)
        if (retained >= 1f) return
        bitmaps.trimToFraction(retained)
        FolderPreviewGenerator.trimMemory(retained)
        NetworkThumbnailGenerator.trimMemory(retained)
    }

    // Since API 34 only UI_HIDDEN and BACKGROUND reach apps; the RUNNING_* levels still arrive on
    // older releases, where the process keeps running and only needs to give some memory back.
    internal fun retainedFractionFor(level: Int): Float =
        when {
            level >= ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN -> 0f
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE -> 0.5f
            else -> 1f
        }
}

internal fun <K : Any, V : Any> LruCache<K, V>.trimToFraction(retained: Float) {
    if (retained <= 0f) evictAll() else trimToSize((size() * retained).toInt())
}
