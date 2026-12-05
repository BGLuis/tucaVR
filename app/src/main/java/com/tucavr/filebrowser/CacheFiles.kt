package com.tucavr.filebrowser

import java.io.File
import java.io.IOException
import java.io.OutputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption

object CacheFiles {
    private const val TEMP_SUFFIX = ".tmp"

    /**
     * Writes [target] through a temporary file in the same directory and renames it into place,
     * so a reader never decodes a half-written file after a crash, a kill or a full disk.
     * [write] returns false when it could not write everything: Bitmap.compress swallows the
     * stream's IOException and only reports it that way. Returns false and leaves [target]
     * untouched when anything fails.
     */
    fun writeAtomically(
        target: File,
        write: (OutputStream) -> Boolean,
    ): Boolean {
        val dir = target.parentFile ?: return false
        var temp: File? = null
        return try {
            dir.mkdirs()
            temp = File.createTempFile(target.name, TEMP_SUFFIX, dir)
            if (!temp.outputStream().use(write)) throw IOException("incomplete write of ${target.name}")
            Files.move(temp.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING)
            true
        } catch (e: Exception) {
            temp?.delete()
            false
        }
    }
}
