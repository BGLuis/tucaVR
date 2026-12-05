package com.tucavr.filebrowser

import java.io.File
import java.io.OutputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption

object CacheFiles {
    private const val TEMP_SUFFIX = ".tmp"

    /**
     * Writes [target] through a temporary file in the same directory and renames it into place,
     * so a reader never decodes a half-written file after a crash, a kill or a full disk.
     * Returns false and leaves [target] untouched when anything fails.
     */
    fun writeAtomically(
        target: File,
        write: (OutputStream) -> Unit,
    ): Boolean {
        val dir = target.parentFile ?: return false
        var temp: File? = null
        return try {
            dir.mkdirs()
            temp = File.createTempFile(target.name, TEMP_SUFFIX, dir)
            temp.outputStream().use(write)
            Files.move(temp.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING)
            true
        } catch (e: Exception) {
            temp?.delete()
            false
        }
    }

    internal fun isTemporary(file: File): Boolean = file.name.endsWith(TEMP_SUFFIX)
}
