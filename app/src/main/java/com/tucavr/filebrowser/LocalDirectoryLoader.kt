package com.tucavr.filebrowser

import com.tucavr.history.PlaybackHistory
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext
import java.io.File

/**
 * Coordinates local directory listing, batch Room history enrichment, and asynchronous
 * subfolder summary computation while cancelling stale loads on navigation.
 */
internal class LocalDirectoryLoader(
    private val scope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val listMedia: suspend (File) -> List<MediaEntry> = { DirectoryLister.listMedia(it) },
    private val batchHistoryFor: suspend (List<MediaEntry>) -> Map<String, PlaybackHistory>,
    private val folderSummaryFor: suspend (String) -> FolderSummary? = { FolderPreviewGenerator.getSummary(it) },
) {
    companion object {
        private const val SUMMARY_CONCURRENCY = 4
    }

    private var currentRequestId: Long = 0L
    private var activeJob: Job? = null

    fun cancel() {
        currentRequestId++
        activeJob?.cancel()
        activeJob = null
    }

    fun loadDirectory(
        dir: File,
        onEntriesReady: (entries: List<MediaEntry>, summaries: Map<String, FolderSummary>) -> Unit,
    ) {
        val requestId = ++currentRequestId
        activeJob?.cancel()

        activeJob =
            scope.launch {
                val rawEntries = withContext(ioDispatcher) { listMedia(dir) }
                if (requestId != currentRequestId) return@launch

                val videoEntries = rawEntries.filter { it.type == MediaType.VIDEO }
                val historyByPath =
                    if (videoEntries.isEmpty()) {
                        emptyMap()
                    } else {
                        withContext(ioDispatcher) { batchHistoryFor(videoEntries) }
                    }
                if (requestId != currentRequestId) return@launch

                val initialEntries =
                    rawEntries.map { entry ->
                        if (entry.type == MediaType.VIDEO) {
                            val f3d = MediaFilterEngine.detectFormat3DFromFilename(entry.name)
                            entry.withHistory(historyByPath[entry.path]).copy(format3DHint = f3d)
                        } else {
                            entry
                        }
                    }

                // Emit immediate listing + batch history before scanning subfolders.
                onEntriesReady(initialEntries, emptyMap())

                val directories = initialEntries.filter { it.type == MediaType.DIRECTORY }
                if (directories.isEmpty()) return@launch

                val semaphore = Semaphore(SUMMARY_CONCURRENCY)
                val summaries =
                    withContext(ioDispatcher) {
                        coroutineScope {
                            directories
                                .map { entry ->
                                    async {
                                        semaphore.withPermit {
                                            if (!isActive || requestId != currentRequestId) return@withPermit null
                                            folderSummaryFor(entry.path)?.let { entry.path to it }
                                        }
                                    }
                                }
                                .awaitAll()
                                .filterNotNull()
                                .toMap()
                        }
                    }
                if (requestId != currentRequestId || summaries.isEmpty()) return@launch

                val enriched =
                    initialEntries.map { entry ->
                        if (entry.type == MediaType.DIRECTORY) {
                            summaries[entry.path]?.let { summary -> entry.copy(itemCount = summary.totalItems) } ?: entry
                        } else {
                            entry
                        }
                    }
                onEntriesReady(enriched, summaries)
            }
    }
}
