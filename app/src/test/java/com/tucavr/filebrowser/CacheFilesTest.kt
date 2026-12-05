package com.tucavr.filebrowser

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.IOException

class CacheFilesTest {
    @get:Rule
    val tmp = TemporaryFolder()

    @Test
    fun aCompletedWriteReplacesTheTargetAndLeavesNoTemporaryFile() {
        val dir = File(tmp.root, "thumbnails_v2")
        val target = File(dir, "key.jpg")

        assertTrue(CacheFiles.writeAtomically(target) { it.write(byteArrayOf(1, 2, 3)) })
        assertTrue(CacheFiles.writeAtomically(target) { it.write(byteArrayOf(4, 5)) })

        assertArrayEquals(byteArrayOf(4, 5), target.readBytes())
        assertEquals(listOf("key.jpg"), dir.list()!!.toList())
    }

    @Test
    fun aWriteThatFailsHalfwayKeepsThePreviousFileIntact() {
        val dir = File(tmp.root, "thumbnails_v2")
        val target = File(dir, "key.jpg")
        CacheFiles.writeAtomically(target) { it.write(byteArrayOf(1, 2, 3)) }

        val written =
            CacheFiles.writeAtomically(target) {
                it.write(byteArrayOf(9, 9))
                throw IOException("disk full")
            }

        assertFalse(written)
        assertArrayEquals(byteArrayOf(1, 2, 3), target.readBytes())
        assertEquals(listOf("key.jpg"), dir.list()!!.toList())
    }

    @Test
    fun aWriteThatFailsBeforeAnyFileExistedLeavesNothingToDecode() {
        val target = File(tmp.root, "dlna_thumbnails/key.jpg")

        assertFalse(CacheFiles.writeAtomically(target) { throw IOException("encoder failed") })

        assertFalse(target.exists())
        assertEquals(0, target.parentFile!!.list()!!.size)
    }
}
