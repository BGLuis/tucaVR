package com.tucavr.screens.adapters

import androidx.recyclerview.widget.ListAdapter
import com.tucavr.TestPaths
import com.tucavr.filebrowser.MediaEntry
import com.tucavr.filebrowser.MediaType
import com.tucavr.filebrowser.ViewMode
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class FileAdapterTest {
    private fun video(
        name: String,
        progress: Float? = null,
    ) = MediaEntry(
        name = name,
        path = "/movies/$name",
        sizeBytes = 1024L,
        lastModified = 0L,
        type = MediaType.VIDEO,
        progressFraction = progress,
    )

    @Test
    fun fileAdapterExtendsListAdapterAndUsesDiffUtilWithoutNotifyDataSetChanged() {
        assertEquals(ListAdapter::class.java, FileAdapter::class.java.superclass)

        val file = File(TestPaths.mainSources, "com/tucavr/screens/adapters/FileAdapter.kt")
        assertTrue(file.isFile)
        val content = file.readText()

        val submitBody = content.substringAfter("fun submit(").substringBefore("\n    inner class ViewHolder")
        assertFalse("submit() must not call notifyDataSetChanged()", submitBody.contains("notifyDataSetChanged"))
        assertTrue("submit() must call submitList()", submitBody.contains("submitList("))

        val detachBody = content.substringAfter("override fun onDetachedFromRecyclerView(").substringBefore("\n    fun selectEntry")
        assertTrue("onDetachedFromRecyclerView must cancel active jobs", detachBody.contains("cancelAllJobs()"))
    }

    @Test
    fun diffCallbackPreservesUnchangedVideosWhenFoldersArePruned() {
        val oldItem = FileAdapter.Row.Item(video("a.mp4"), ViewMode.GRID, "")
        val newItem = FileAdapter.Row.Item(video("a.mp4"), ViewMode.GRID, "")

        assertTrue(FileAdapter.DIFF_CALLBACK.areItemsTheSame(oldItem, newItem))
        assertTrue(FileAdapter.DIFF_CALLBACK.areContentsTheSame(oldItem, newItem))
    }

    @Test
    fun diffCallbackForcesViewTypeChangeOnViewModeSwitchAndRebindsOnSearchQueryChange() {
        val grid = FileAdapter.Row.Item(video("a.mp4"), ViewMode.GRID, "")
        val list = FileAdapter.Row.Item(video("a.mp4"), ViewMode.LIST, "")
        val searched = FileAdapter.Row.Item(video("a.mp4"), ViewMode.GRID, "a")

        assertFalse(
            "Switching GRID/LIST changes itemViewType so items must not match",
            FileAdapter.DIFF_CALLBACK.areItemsTheSame(grid, list),
        )
        assertTrue(FileAdapter.DIFF_CALLBACK.areItemsTheSame(grid, searched))
        assertFalse("Search highlight must rebind row contents", FileAdapter.DIFF_CALLBACK.areContentsTheSame(grid, searched))
    }

    @Test
    fun shouldLoadLocalFolderPreviewSkipsFolderPreviewGeneratorInNetworkMode() {
        assertFalse(FileAdapter.shouldLoadLocalFolderPreview(isNetworkMode = true, hasFolderMosaicLoader = false))
        assertFalse(FileAdapter.shouldLoadLocalFolderPreview(isNetworkMode = true, hasFolderMosaicLoader = true))
        assertFalse(FileAdapter.shouldLoadLocalFolderPreview(isNetworkMode = false, hasFolderMosaicLoader = true))
        assertTrue(FileAdapter.shouldLoadLocalFolderPreview(isNetworkMode = false, hasFolderMosaicLoader = false))
    }

    @Test
    fun networkDlnaScreenUsesRecyclerViewInsteadOfScrollViewRowInflation() {
        val file = File(TestPaths.mainSources, "com/tucavr/screens/NetworkDlnaScreen.kt")
        assertTrue(file.isFile)
        val content = file.readText()

        assertTrue("NetworkDlnaScreen must use RecyclerView", content.contains("RecyclerView(context)"))
        assertTrue("NetworkDlnaScreen adapter must extend ListAdapter", content.contains("ListAdapter<DlnaItem"))
        assertFalse("NetworkDlnaScreen must not inflate rows inside ScrollView", content.contains("ScrollView("))
    }
}
