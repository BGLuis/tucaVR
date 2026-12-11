package com.tucavr.filebrowser

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class DiskCacheLimitTest {
    @get:Rule
    val tmp = TemporaryFolder()

    private var now = 1_000_000_000L
    private val limit = DiskCacheLimit(maxBytes = 10_000L, clock = { now })

    private fun dir(name: String = "thumbnails_v2") = File(tmp.root, name).apply { mkdirs() }

    private fun write(
        dir: File,
        name: String,
        bytes: Int,
    ): File {
        now += 60_000L
        return File(dir, name).apply {
            writeBytes(ByteArray(bytes))
            setLastModified(now)
            limit.recordWrite(this)
        }
    }

    private fun bytesIn(dir: File) = dir.listFiles()!!.sumOf { it.length() }

    @Test
    fun theDirectoryNeverStaysAboveItsLimitAndKeepsTheNewestEntries() {
        val dir = dir()

        repeat(40) { i ->
            write(dir, "thumb-$i.jpg", 1_000)
            assertTrue("after write $i: ${bytesIn(dir)} bytes", bytesIn(dir) <= limit.maxBytes)
        }

        assertTrue(File(dir, "thumb-39.jpg").exists())
        assertFalse(File(dir, "thumb-0.jpg").exists())
    }

    @Test
    fun aThumbnailReadRecentlySurvivesOverOlderUnreadOnes() {
        val dir = dir()
        val first = write(dir, "first.jpg", 3_000)
        write(dir, "second.jpg", 3_000)
        write(dir, "third.jpg", 3_000)

        now += 60_000L
        limit.recordHit(first)
        write(dir, "fourth.jpg", 3_000)

        assertTrue(first.exists())
        assertFalse(File(dir, "second.jpg").exists())
        assertTrue(bytesIn(dir) <= limit.maxBytes)
    }

    @Test
    fun aDirectoryLeftOversizedByAnOlderVersionIsTrimmedOnTheFirstWrite() {
        val dir = dir("network_scrub_strips")
        repeat(30) { i ->
            File(dir, "old-$i.rgba").apply {
                writeBytes(ByteArray(1_000))
                setLastModified(now + i)
            }
        }

        write(dir, "new.rgba", 1_000)

        assertTrue(bytesIn(dir) <= limit.maxBytes)
        assertTrue(File(dir, "new.rgba").exists())
    }

    @Test
    fun aDirectoryUnderItsLimitIsLeftAlone() {
        val dir = dir("dlna_thumbnails")
        repeat(5) { i -> write(dir, "art-$i.jpg", 1_000) }

        assertEquals(5, dir.list()!!.size)
    }
}
