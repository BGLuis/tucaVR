package com.tucavr.filebrowser

import java.io.File

/**
 * Keeps one cache directory at or below [maxBytes]. A read hit touches its file, so trimming by
 * oldest `lastModified` drops the least recently used entries first; that is also the order in
 * which Android itself clears `cacheDir` under storage pressure.
 *
 * The directory is scanned on the first write of the process and then only when the running
 * total of written bytes passes [maxBytes]; a trim goes down to 90% of it so the next writes do
 * not rescan the directory every time.
 */
class DiskCacheLimit(
    val maxBytes: Long,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private var knownBytes = UNKNOWN

    fun recordHit(file: File) {
        file.setLastModified(clock())
    }

    @Synchronized
    fun recordWrite(file: File) {
        val dir = file.parentFile ?: return
        knownBytes = if (knownBytes == UNKNOWN) sizeOf(dir) else knownBytes + file.length()
        if (knownBytes > maxBytes) knownBytes = trim(dir)
    }

    @Synchronized
    internal fun trim(dir: File): Long {
        val files = dir.listFiles()?.filter { it.isFile } ?: return 0L
        var total = files.sumOf { it.length() }
        if (total <= maxBytes) return total
        val target = maxBytes / 10 * 9
        for (file in files.sortedBy { it.lastModified() }) {
            if (total <= target) break
            val length = file.length()
            if (file.delete()) total -= length
        }
        return total
    }

    private fun sizeOf(dir: File): Long = dir.listFiles()?.filter { it.isFile }?.sumOf { it.length() } ?: 0L

    private companion object {
        const val UNKNOWN = -1L
    }
}
