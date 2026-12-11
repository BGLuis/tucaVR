package com.tucavr.screens

import android.content.Context
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.ProgressBar
import androidx.recyclerview.widget.DiffUtil
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.ListAdapter
import androidx.recyclerview.widget.RecyclerView
import com.tucavr.R
import com.tucavr.VRActivity
import com.tucavr.designsystem.VoidListRow
import com.tucavr.designsystem.VoidPanelChrome
import com.tucavr.designsystem.VoidText
import com.tucavr.designsystem.VoidTheme
import com.tucavr.filebrowser.DlnaThumbnailFetcher
import com.tucavr.filebrowser.DlnaThumbnailPolicy
import com.tucavr.network.NetworkError
import com.tucavr.network.SavedServer
import com.tucavr.network.SavedServerDao
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.ArrayDeque
import java.util.Locale

data class DlnaItem(
    val id: String,
    val title: String,
    val isContainer: Boolean,
    val url: String?,
    val sizeBytes: Long,
    val durationSec: Double,
    val resolution: String?,
    val thumbnailUrl: String?,
)

/**
 * T7.5: UPnP / DLNA (MediaServer) browser screen backed by a recycled [RecyclerView].
 */
class NetworkDlnaScreen(
    private val context: Context,
    private val activity: VRActivity,
    private val host: ScreenHost,
    private val scope: CoroutineScope,
    @Suppress("unused")
    private val savedServerDao: SavedServerDao,
    private val onPlayDlna: (server: SavedServer, title: String, url: String, sizeBytes: Long) -> Unit,
    private val onBack: () -> Unit,
) {
    private val folderStack = ArrayDeque<Pair<String, String>>()
    private var currentServer: SavedServer? = null
    private var currentItems: List<DlnaItem> = emptyList()
    private var loadJob: Job? = null

    private var recyclerView: RecyclerView? = null
    private var adapter: DlnaAdapter? = null
    private var emptyLabel: android.widget.TextView? = null
    private var fileProgressBar: ProgressBar? = null
    private var fileStatusLabel: android.widget.TextView? = null

    fun renderFiles(
        server: SavedServer,
        objectId: String = "0",
    ) {
        loadJob?.cancel()
        currentServer = server
        if (folderStack.isEmpty()) {
            folderStack.push(Pair("0", server.name))
        }

        val root = VoidPanelChrome.newRoot(context)
        val currentFolder = folderStack.peek() ?: Pair("0", server.name)

        root.addView(
            VoidPanelChrome.buildHeader(
                context,
                title = currentFolder.second,
                onBack = { handleBack() },
            ),
        )

        val progressRow =
            LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = android.view.Gravity.CENTER_VERTICAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    ).also {
                        it.bottomMargin = VoidTheme.dpToPx(context, 8f)
                    }
            }

        fileProgressBar =
            ProgressBar(context).apply {
                isIndeterminate = true
                visibility = View.GONE
                layoutParams =
                    LinearLayout.LayoutParams(
                        VoidTheme.dpToPx(context, 24f),
                        VoidTheme.dpToPx(context, 24f),
                    ).also {
                        it.marginEnd = VoidTheme.dpToPx(context, 8f)
                    }
            }
        progressRow.addView(fileProgressBar)

        fileStatusLabel = VoidText.body(context, "", sizeSp = 14f, secondary = true)
        progressRow.addView(fileStatusLabel)
        root.addView(progressRow)

        val emptyView =
            VoidText.body(
                context,
                context.getString(R.string.network_dlna_no_items),
                sizeSp = 16f,
                secondary = true,
            ).apply {
                visibility = View.GONE
                layoutParams =
                    LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    )
            }
        emptyLabel = emptyView
        root.addView(emptyView)

        val dlnaAdapter =
            DlnaAdapter(
                context = context,
                scope = scope,
                metaProvider = ::buildItemMeta,
                onItemClick = { item ->
                    val activeServer = currentServer ?: return@DlnaAdapter
                    if (item.isContainer) {
                        folderStack.push(Pair(item.id, item.title))
                        renderFiles(activeServer, item.id)
                    } else if (!item.url.isNullOrBlank()) {
                        onPlayDlna(activeServer, item.title, item.url, item.sizeBytes)
                    }
                },
            )
        adapter = dlnaAdapter

        val recycler =
            RecyclerView(context).apply {
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f)
                layoutManager = LinearLayoutManager(context)
                itemAnimator = null
                this.adapter = dlnaAdapter
            }
        recyclerView = recycler
        root.addView(recycler)

        host.showScreen(root)
        loadDirectory(currentFolder.first)
    }

    private fun loadDirectory(objectId: String) {
        val server = currentServer ?: return
        loadJob?.cancel()

        fileProgressBar?.visibility = View.VISIBLE
        fileStatusLabel?.text = context.getString(R.string.network_dlna_loading)

        loadJob =
            scope.launch {
                val raw =
                    withContext(Dispatchers.IO) {
                        activity.nativeDlnaBrowse(server.path, objectId, 0, 200)
                    }

                fileProgressBar?.visibility = View.GONE
                if (raw.startsWith("ERROR:")) {
                    fileStatusLabel?.text =
                        context.getString(R.string.network_dlna_error_format, NetworkError.userMessage(context, raw))
                    currentItems = emptyList()
                } else {
                    fileStatusLabel?.text = ""
                    currentItems = parseDlnaItems(raw)
                }
                renderItemsList()
            }
    }

    private fun renderItemsList() {
        val dlnaAdapter = adapter ?: return
        val empty = currentItems.isEmpty()
        emptyLabel?.visibility = if (empty) View.VISIBLE else View.GONE
        recyclerView?.visibility = if (empty) View.GONE else View.VISIBLE
        dlnaAdapter.submitList(currentItems)
    }

    private fun buildItemMeta(item: DlnaItem): String {
        if (item.isContainer) {
            return context.getString(R.string.network_dlna_folder_tag)
        }

        val parts = mutableListOf<String>()
        if (!item.resolution.isNullOrBlank()) {
            parts.add("[${item.resolution}]")
        }
        if (item.durationSec > 0.0) {
            parts.add(formatSeconds(item.durationSec))
        }
        if (item.sizeBytes > 0L) {
            parts.add(formatFileSize(item.sizeBytes))
        }
        return parts.joinToString(" • ")
    }

    private fun formatSeconds(sec: Double): String {
        val totalSec = sec.toLong()
        val h = totalSec / 3600
        val m = (totalSec % 3600) / 60
        val s = totalSec % 60
        return if (h > 0) {
            String.format(Locale.US, "%d:%02d:%02d", h, m, s)
        } else {
            String.format(Locale.US, "%02d:%02d", m, s)
        }
    }

    private fun formatFileSize(bytes: Long): String {
        val mb = bytes / (1024.0 * 1024.0)
        return if (mb >= 1024.0) {
            String.format(Locale.US, "%.2f GB", mb / 1024.0)
        } else {
            String.format(Locale.US, "%.1f MB", mb)
        }
    }

    fun handleBack() {
        loadJob?.cancel()
        if (folderStack.size > 1) {
            folderStack.pop()
            val parent = folderStack.peek() ?: Pair("0", currentServer?.name ?: "DLNA")
            renderFiles(currentServer ?: return, parent.first)
        } else {
            folderStack.clear()
            recyclerView?.adapter = null
            onBack()
        }
    }

    internal fun parseDlnaItems(raw: String): List<DlnaItem> {
        if (raw.isBlank() || raw.startsWith("ERROR:")) {
            return emptyList()
        }

        return raw.lines().filter { it.isNotBlank() }.mapNotNull { line ->
            val parts = line.split("\t")
            val id = parts.getOrNull(0) ?: return@mapNotNull null
            val title = parts.getOrNull(1) ?: "Sem título"
            val isContainer = parts.getOrNull(2) == "1"
            val url = parts.getOrNull(3)?.ifEmpty { null }
            val size = parts.getOrNull(4)?.toLongOrNull()?.takeIf { it >= 0 } ?: 0L
            val dur = parts.getOrNull(5)?.toDoubleOrNull() ?: 0.0
            val resolution = parts.getOrNull(6)?.ifEmpty { null }
            val thumb = parts.getOrNull(7)?.ifEmpty { null }

            DlnaItem(
                id = id,
                title = title,
                isContainer = isContainer,
                url = url,
                sizeBytes = size,
                durationSec = dur,
                resolution = resolution,
                thumbnailUrl = thumb,
            )
        }
    }

    private class DlnaAdapter(
        private val context: Context,
        private val scope: CoroutineScope,
        private val metaProvider: (DlnaItem) -> String,
        private val onItemClick: (DlnaItem) -> Unit,
    ) : ListAdapter<DlnaItem, DlnaAdapter.ViewHolder>(DIFF_CALLBACK) {
        private var adapterJob: Job = SupervisorJob(scope.coroutineContext[Job])
        private var adapterScope: CoroutineScope = CoroutineScope(scope.coroutineContext + adapterJob)
        private val activeHolders = mutableSetOf<ViewHolder>()
        private val attachStateListener =
            object : View.OnAttachStateChangeListener {
                override fun onViewAttachedToWindow(v: View) {
                    ensureAdapterScopeActive()
                }

                override fun onViewDetachedFromWindow(v: View) {
                    cancelAllJobs()
                }
            }

        inner class ViewHolder(val row: VoidListRow) : RecyclerView.ViewHolder(row) {
            var thumbnailJob: Job? = null
            var boundItemId: String? = null
        }

        private fun ensureAdapterScopeActive() {
            if (!adapterJob.isActive) {
                adapterJob = SupervisorJob(scope.coroutineContext[Job])
                adapterScope = CoroutineScope(scope.coroutineContext + adapterJob)
            }
        }

        private fun cancelAllJobs() {
            adapterJob.cancel()
            activeHolders.forEach { holder ->
                holder.thumbnailJob?.cancel()
                holder.thumbnailJob = null
            }
            activeHolders.clear()
        }

        override fun onAttachedToRecyclerView(recyclerView: RecyclerView) {
            super.onAttachedToRecyclerView(recyclerView)
            ensureAdapterScopeActive()
            recyclerView.removeOnAttachStateChangeListener(attachStateListener)
            recyclerView.addOnAttachStateChangeListener(attachStateListener)
        }

        override fun onDetachedFromRecyclerView(recyclerView: RecyclerView) {
            recyclerView.removeOnAttachStateChangeListener(attachStateListener)
            cancelAllJobs()
            super.onDetachedFromRecyclerView(recyclerView)
        }

        override fun onCreateViewHolder(
            parent: ViewGroup,
            viewType: Int,
        ): ViewHolder {
            val row =
                VoidListRow(parent.context).apply {
                    layoutParams =
                        RecyclerView.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT,
                            ViewGroup.LayoutParams.WRAP_CONTENT,
                        ).also {
                            it.bottomMargin = VoidTheme.dpToPx(parent.context, 8f)
                        }
                }
            return ViewHolder(row)
        }

        override fun onBindViewHolder(
            holder: ViewHolder,
            position: Int,
        ) {
            val item = getItem(position)
            holder.thumbnailJob?.cancel()
            holder.thumbnailJob = null
            holder.boundItemId = item.id
            activeHolders.add(holder)

            val icon = if (item.isContainer) R.drawable.ic_folder else R.drawable.ic_movie
            val meta = metaProvider(item)
            val artUrl = item.thumbnailUrl?.takeIf { !item.isContainer && DlnaThumbnailPolicy.isFetchableUrl(it) }
            holder.row.bind(item.title, meta = meta, showThumbnailSlot = artUrl != null, iconResId = icon)
            holder.row.setOnClickListener { onItemClick(item) }

            if (artUrl != null) {
                ensureAdapterScopeActive()
                holder.thumbnailJob =
                    adapterScope.launch {
                        val bitmap =
                            try {
                                DlnaThumbnailFetcher.getThumbnail(context, artUrl)
                            } catch (e: CancellationException) {
                                throw e
                            } catch (_: Exception) {
                                null
                            }
                        if (holder.boundItemId == item.id) {
                            if (bitmap != null) {
                                holder.row.thumbnail.setImageBitmap(bitmap)
                                holder.row.thumbnail.visibility = View.VISIBLE
                            } else {
                                holder.row.thumbnail.visibility = View.GONE
                            }
                        }
                    }
            }
        }

        override fun onViewRecycled(holder: ViewHolder) {
            super.onViewRecycled(holder)
            holder.thumbnailJob?.cancel()
            holder.thumbnailJob = null
            holder.boundItemId = null
            activeHolders.remove(holder)
        }

        companion object {
            private val DIFF_CALLBACK =
                object : DiffUtil.ItemCallback<DlnaItem>() {
                    override fun areItemsTheSame(
                        oldItem: DlnaItem,
                        newItem: DlnaItem,
                    ): Boolean = oldItem.id == newItem.id && oldItem.isContainer == newItem.isContainer

                    override fun areContentsTheSame(
                        oldItem: DlnaItem,
                        newItem: DlnaItem,
                    ): Boolean = oldItem == newItem
                }
        }
    }
}
