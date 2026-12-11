package com.tucavr.screens.adapters

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Typeface
import android.text.SpannableString
import android.text.style.ForegroundColorSpan
import android.text.style.StyleSpan
import android.view.View
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.LinearLayout
import androidx.recyclerview.widget.DiffUtil
import androidx.recyclerview.widget.ListAdapter
import androidx.recyclerview.widget.RecyclerView
import com.tucavr.R
import com.tucavr.designsystem.VoidGridCard
import com.tucavr.designsystem.VoidListRow
import com.tucavr.designsystem.VoidTheme
import com.tucavr.filebrowser.FolderPreviewGenerator
import com.tucavr.filebrowser.MediaEntry
import com.tucavr.filebrowser.MediaFilterEngine
import com.tucavr.filebrowser.MediaMetadataCacheEntry
import com.tucavr.filebrowser.MediaType
import com.tucavr.filebrowser.ThumbnailGenerator
import com.tucavr.filebrowser.ViewMode
import com.tucavr.history.formatDurationMs
import com.tucavr.navigation.PlaybackSource
import com.tucavr.screens.ContextRailHost
import com.tucavr.screens.formatFileSize
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch

/**
 * Unified adaptive adapter for local and network media listings.
 * Supports list ([VoidListRow]) and grid ([VoidGridCard]) layouts, search highlights,
 * 3D/type badges, folder thumbnail mosaics, and resume progress bars.
 */
class FileAdapter(
    private val context: Context,
    private val scope: CoroutineScope,
    private val onUpClick: () -> Unit,
    private val onDirectoryClick: (MediaEntry) -> Unit,
    /** Tapping Play or double-tapping a media item starts playback immediately. */
    private val onVideoClick: (MediaEntry) -> Unit,
    private val onVideoDoubleClick: (MediaEntry) -> Unit = onVideoClick,
    private val thumbnailLoader: (suspend (MediaEntry) -> Bitmap?)? = null,
    private val folderMosaicLoader: (suspend (MediaEntry) -> Bitmap?)? = null,
    /**
     * Read-only Room metadata cache lookup (`media_metadata_cache`) for resolution/duration
     * badges — never triggers native Rust metadata extraction.
     */
    private val metadataBadgeLoader: (suspend (MediaEntry) -> MediaMetadataCacheEntry?)? = null,
    private val onFileSelected: ((MediaEntry) -> Unit)? = null,
    private val contextRailHost: ContextRailHost? = null,
    private val isNetworkMode: Boolean = thumbnailLoader != null,
) : ListAdapter<FileAdapter.Row, FileAdapter.ViewHolder>(DIFF_CALLBACK) {
    sealed class Row {
        data object Up : Row()

        data class Item(
            val entry: MediaEntry,
            val viewMode: ViewMode,
            val searchQuery: String,
        ) : Row()
    }

    private var currentViewMode: ViewMode = ViewMode.GRID
    private var currentSearchQuery: String = ""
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

    var selectedEntryPath: String? = null
        private set

    companion object {
        private const val VIEW_TYPE_UP = 0
        private const val VIEW_TYPE_LIST_ITEM = 1
        private const val VIEW_TYPE_GRID_ITEM = 2
        private const val PAYLOAD_SELECTION_CHANGED = "PAYLOAD_SELECTION_CHANGED"

        internal val DIFF_CALLBACK =
            object : DiffUtil.ItemCallback<Row>() {
                override fun areItemsTheSame(
                    oldItem: Row,
                    newItem: Row,
                ): Boolean =
                    when {
                        oldItem is Row.Up && newItem is Row.Up -> true
                        oldItem is Row.Item && newItem is Row.Item ->
                            oldItem.entry.path == newItem.entry.path && oldItem.viewMode == newItem.viewMode
                        else -> false
                    }

                override fun areContentsTheSame(
                    oldItem: Row,
                    newItem: Row,
                ): Boolean = oldItem == newItem
            }

        internal fun buildRows(
            entries: List<MediaEntry>,
            showUp: Boolean,
            viewMode: ViewMode,
            searchQuery: String,
        ): List<Row> =
            buildList(entries.size + if (showUp) 1 else 0) {
                if (showUp) add(Row.Up)
                entries.forEach { add(Row.Item(it, viewMode, searchQuery)) }
            }

        internal fun shouldLoadLocalFolderPreview(
            isNetworkMode: Boolean,
            hasFolderMosaicLoader: Boolean,
        ): Boolean = !isNetworkMode && !hasFolderMosaicLoader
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
            holder.badgeJob?.cancel()
            holder.badgeJob = null
        }
        activeHolders.clear()
    }

    override fun onAttachedToRecyclerView(recyclerView: RecyclerView) {
        super.onAttachedToRecyclerView(recyclerView)
        recyclerView.itemAnimator = null
        ensureAdapterScopeActive()
        recyclerView.removeOnAttachStateChangeListener(attachStateListener)
        recyclerView.addOnAttachStateChangeListener(attachStateListener)
    }

    override fun onDetachedFromRecyclerView(recyclerView: RecyclerView) {
        recyclerView.removeOnAttachStateChangeListener(attachStateListener)
        cancelAllJobs()
        super.onDetachedFromRecyclerView(recyclerView)
    }

    fun selectEntry(entry: MediaEntry) {
        val previousSelectedPath = selectedEntryPath
        if (previousSelectedPath == entry.path) {
            onVideoClick(entry)
            return
        }

        selectedEntryPath = entry.path

        if (previousSelectedPath != null) {
            val oldIndex = currentList.indexOfFirst { it is Row.Item && it.entry.path == previousSelectedPath }
            if (oldIndex >= 0) notifyItemChanged(oldIndex, PAYLOAD_SELECTION_CHANGED)
        }
        val newIndex = currentList.indexOfFirst { it is Row.Item && it.entry.path == entry.path }
        if (newIndex >= 0) notifyItemChanged(newIndex, PAYLOAD_SELECTION_CHANGED)

        onFileSelected?.invoke(entry)
        if (onFileSelected == null && contextRailHost != null) {
            contextRailHost.showFileDetail(
                entry = entry,
                source = PlaybackSource.LocalFile(entry.path, entry.sizeBytes),
                onPlay = { _ ->
                    onVideoClick(entry)
                },
            )
        }
    }

    fun clearSelection() {
        val previousSelectedPath = selectedEntryPath
        selectedEntryPath = null
        if (previousSelectedPath != null) {
            val oldIndex = currentList.indexOfFirst { it is Row.Item && it.entry.path == previousSelectedPath }
            if (oldIndex >= 0) notifyItemChanged(oldIndex, PAYLOAD_SELECTION_CHANGED)
        }
    }

    fun submit(
        entries: List<MediaEntry>,
        showUp: Boolean,
        viewMode: ViewMode = currentViewMode,
        searchQuery: String = "",
    ) {
        currentViewMode = viewMode
        currentSearchQuery = searchQuery

        if (selectedEntryPath != null && entries.none { it.path == selectedEntryPath }) {
            selectedEntryPath = null
        }

        submitList(buildRows(entries, showUp, viewMode, searchQuery))
    }

    inner class ViewHolder(val view: View) : RecyclerView.ViewHolder(view) {
        var thumbnailJob: Job? = null
        var badgeJob: Job? = null
        var boundEntry: MediaEntry? = null
    }

    override fun getItemViewType(position: Int): Int {
        return when (val row = getItem(position)) {
            is Row.Up -> VIEW_TYPE_UP
            is Row.Item -> if (row.viewMode == ViewMode.LIST) VIEW_TYPE_LIST_ITEM else VIEW_TYPE_GRID_ITEM
        }
    }

    override fun onCreateViewHolder(
        parent: ViewGroup,
        viewType: Int,
    ): ViewHolder {
        val view: View =
            when (viewType) {
                VIEW_TYPE_UP, VIEW_TYPE_LIST_ITEM -> {
                    VoidListRow(parent.context).apply {
                        layoutParams =
                            LinearLayout.LayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                            ).also { it.bottomMargin = VoidTheme.dpToPx(parent.context, 8f) }
                    }
                }
                VIEW_TYPE_GRID_ITEM -> {
                    VoidGridCard(parent.context).apply {
                        val cardMargin = VoidTheme.dpToPx(parent.context, 6f)
                        layoutParams =
                            ViewGroup.MarginLayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                            ).apply {
                                setMargins(cardMargin, cardMargin, cardMargin, cardMargin)
                            }
                    }
                }
                else -> VoidListRow(parent.context)
            }
        return ViewHolder(view)
    }

    override fun onBindViewHolder(
        holder: ViewHolder,
        position: Int,
        payloads: MutableList<Any>,
    ) {
        if (payloads.isNotEmpty() && payloads.contains(PAYLOAD_SELECTION_CHANGED)) {
            val row = currentList.getOrNull(position)
            if (row is Row.Item) {
                val isSelected = row.entry.path == selectedEntryPath
                val isDir = row.entry.type == MediaType.DIRECTORY
                if (holder.view is VoidListRow) {
                    val onPlayRowAction: (() -> Unit)? =
                        if (!isDir) {
                            { onVideoClick(row.entry) }
                        } else {
                            null
                        }
                    holder.view.setSelectedRow(isSelected, onPlayRowAction)
                } else if (holder.view is VoidGridCard) {
                    holder.view.setSelectedCard(isSelected, isFolder = isDir)
                }
                return
            }
        }
        super.onBindViewHolder(holder, position, payloads)
    }

    override fun onBindViewHolder(
        holder: ViewHolder,
        position: Int,
    ) {
        holder.thumbnailJob?.cancel()
        holder.badgeJob?.cancel()
        holder.badgeJob = null
        holder.boundEntry = null
        holder.itemView.setOnTouchListener(null)
        holder.itemView.setOnClickListener(null)
        activeHolders.add(holder)

        when (val row = getItem(position)) {
            is Row.Up -> bindUpRow(holder)
            is Row.Item -> bindItemRow(holder, row.entry, row.searchQuery)
        }
    }

    override fun onViewRecycled(holder: ViewHolder) {
        super.onViewRecycled(holder)
        holder.thumbnailJob?.cancel()
        holder.thumbnailJob = null
        holder.badgeJob?.cancel()
        holder.badgeJob = null
        holder.boundEntry = null
        activeHolders.remove(holder)
    }

    private fun bindUpRow(holder: ViewHolder) {
        if (holder.view is VoidListRow) {
            holder.view.thumbnail.setImageBitmap(null)
            holder.view.bind(
                context.getString(R.string.browser_row_up).trim(),
                showThumbnailSlot = false,
                iconResId = R.drawable.ic_arrow_up,
            )
        }
        holder.itemView.setOnClickListener {
            clearSelection()
            onUpClick()
        }
    }

    private fun bindItemRow(
        holder: ViewHolder,
        entry: MediaEntry,
        searchQuery: String,
    ) {
        val isDir = entry.type == MediaType.DIRECTORY
        val isVideo = entry.type == MediaType.VIDEO
        val isImage = entry.type == MediaType.IMAGE

        // Highlight matching search tokens in item name.
        val displayName = buildHighlightedText(entry.name, searchQuery)

        val iconRes =
            when (entry.type) {
                MediaType.DIRECTORY -> R.drawable.ic_folder
                MediaType.VIDEO -> R.drawable.ic_movie
                MediaType.AUDIO -> R.drawable.ic_audio
                MediaType.IMAGE -> R.drawable.ic_image
            }

        val meta =
            when {
                isDir ->
                    entry.itemCount?.let { count ->
                        context.resources.getQuantityString(
                            R.plurals.browser_folder_summary_format,
                            count,
                            "",
                            count,
                        ).removePrefix(" · ")
                    }
                isVideo -> formatFileSize(context, entry.sizeBytes)
                entry.sizeBytes > 0 -> formatFileSize(context, entry.sizeBytes)
                else -> null
            }

        val isSelected = entry.path == selectedEntryPath
        val onPlayRowAction: (() -> Unit)? =
            if (!isDir) {
                { onVideoClick(entry) }
            } else {
                null
            }

        if (holder.view is VoidListRow) {
            holder.view.bind(
                title = displayName.toString(),
                meta = meta,
                showThumbnailSlot = isVideo || isDir || isImage,
                iconResId = iconRes,
                isSelected = isSelected,
                onPlayClick = onPlayRowAction,
                isFolder = isDir,
            )
            holder.view.titleView.text = displayName
        } else if (holder.view is VoidGridCard) {
            holder.view.bind(
                title = displayName,
                meta = meta,
                format3D = entry.format3DHint,
                iconResId = iconRes,
                isFolder = isDir,
                progressFraction = entry.progressFraction,
                isSelected = isSelected,
            )
        }

        // Configuração de cliques e carregamento assíncrono de miniaturas
        if (isDir) {
            holder.boundEntry = entry
            holder.itemView.setOnClickListener {
                clearSelection()
                onDirectoryClick(entry)
            }

            val runLocalPreview = shouldLoadLocalFolderPreview(isNetworkMode, folderMosaicLoader != null)
            if (runLocalPreview || folderMosaicLoader != null) {
                ensureAdapterScopeActive()
                holder.thumbnailJob =
                    adapterScope.launch {
                        if (runLocalPreview) {
                            val summary = FolderPreviewGenerator.getSummary(entry.path)
                            if (summary != null && holder.boundEntry?.path == entry.path) {
                                val summaryMeta =
                                    if (summary.videoCount > 0) {
                                        val items =
                                            context.resources.getQuantityString(
                                                R.plurals.browser_folder_summary_items_count,
                                                summary.totalItems,
                                                summary.totalItems,
                                            )
                                        val videos =
                                            context.resources.getQuantityString(
                                                R.plurals.browser_folder_summary_videos_count,
                                                summary.videoCount,
                                                summary.videoCount,
                                            )
                                        context.getString(R.string.browser_folder_summary_combined, items, videos)
                                    } else {
                                        context.resources.getQuantityString(
                                            R.plurals.browser_folder_summary_items_count,
                                            summary.totalItems,
                                            summary.totalItems,
                                        )
                                    }

                                if (holder.view is VoidListRow) {
                                    holder.view.metaView.text = summaryMeta
                                    holder.view.metaView.visibility = View.VISIBLE
                                } else if (holder.view is VoidGridCard) {
                                    holder.view.metaView.text = summaryMeta
                                    holder.view.metaView.visibility = View.VISIBLE
                                }
                            }
                        }

                        val folderMosaic =
                            if (folderMosaicLoader != null) {
                                folderMosaicLoader.invoke(entry)
                            } else {
                                FolderPreviewGenerator.getFolderMosaic(context, entry.path, thumbnailLoader)
                            }

                        if (folderMosaic != null && holder.boundEntry?.path == entry.path) {
                            val thumbView = (holder.view as? VoidListRow)?.thumbnail ?: (holder.view as? VoidGridCard)?.thumbnail
                            thumbView?.apply {
                                scaleType = ImageView.ScaleType.CENTER_CROP
                                setPadding(0, 0, 0, 0)
                                colorFilter = null
                                setImageBitmap(folderMosaic)
                            }
                            if (holder.view is VoidListRow) holder.view.thumbnail.visibility = View.VISIBLE
                        }
                    }
            }
        } else {
            holder.boundEntry = entry
            holder.itemView.setOnClickListener { selectEntry(entry) }

            ensureAdapterScopeActive()
            holder.thumbnailJob =
                adapterScope.launch {
                    val bitmap =
                        if (thumbnailLoader != null) {
                            thumbnailLoader.invoke(entry)
                        } else {
                            ThumbnailGenerator.getThumbnail(context, entry)
                        }

                    if (bitmap != null && holder.boundEntry?.path == entry.path) {
                        if (holder.view is VoidListRow) {
                            holder.view.thumbnail.setImageBitmap(bitmap)
                            holder.view.thumbnail.visibility = View.VISIBLE
                        } else if (holder.view is VoidGridCard) {
                            holder.view.thumbnail.setImageBitmap(bitmap)
                        }
                    }
                }

            if (isVideo && metadataBadgeLoader != null) {
                holder.badgeJob =
                    adapterScope.launch {
                        val summary = metadataBadgeLoader.invoke(entry)
                        val badge = summary?.let { formatMetadataBadge(it) }
                        if (badge != null && holder.boundEntry?.path == entry.path) {
                            val combinedMeta = if (meta != null) "$meta · $badge" else badge
                            if (holder.view is VoidListRow) {
                                holder.view.metaView.text = combinedMeta
                                holder.view.metaView.visibility = View.VISIBLE
                            } else if (holder.view is VoidGridCard) {
                                holder.view.metaView.text = combinedMeta
                                holder.view.metaView.visibility = View.VISIBLE
                            }
                        }
                    }
            }
        }
    }

    // "1920x1080 · 12:34" -- só entra o que o cache efetivamente conhece; nenhum
    // campo obrigatório (uma entrada de áudio, por exemplo, não tem dimensões).
    private fun formatMetadataBadge(summary: MediaMetadataCacheEntry): String? {
        val parts = mutableListOf<String>()
        if (summary.videoWidth > 0 && summary.videoHeight > 0) {
            parts.add("${summary.videoWidth}x${summary.videoHeight}")
        }
        if (summary.durationMs > 0) {
            parts.add(formatDurationMs(summary.durationMs))
        }
        return if (parts.isEmpty()) null else parts.joinToString(" · ")
    }

    private fun buildHighlightedText(
        text: String,
        query: String,
    ): CharSequence {
        if (query.isBlank()) return text
        val ranges = MediaFilterEngine.findHighlightRanges(text, query)
        if (ranges.isEmpty()) return text

        val spannable = SpannableString(text)
        val accentColor = android.graphics.Color.parseColor("#E5A93C")
        ranges.forEach { range ->
            val start = range.first.coerceIn(0, text.length)
            val end = (range.last + 1).coerceIn(0, text.length)
            if (start < end) {
                spannable.setSpan(ForegroundColorSpan(accentColor), start, end, SpannableString.SPAN_EXCLUSIVE_EXCLUSIVE)
                spannable.setSpan(StyleSpan(Typeface.BOLD), start, end, SpannableString.SPAN_EXCLUSIVE_EXCLUSIVE)
            }
        }
        return spannable
    }
}
