package com.tucavr.screens.components

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Bitmap
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import com.tucavr.R
import com.tucavr.VRActivity
import com.tucavr.codec.CodecCapabilityManager
import com.tucavr.codec.CodecSupportStatus
import com.tucavr.designsystem.VoidButton
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidTheme
import com.tucavr.download.DownloadRepository
import com.tucavr.download.InsufficientSpaceException
import com.tucavr.filebrowser.Format3DType
import com.tucavr.filebrowser.MediaEntry
import com.tucavr.filebrowser.MediaMetadataReader
import com.tucavr.filebrowser.MediaType
import com.tucavr.filebrowser.NetworkThumbnailGenerator
import com.tucavr.filebrowser.ThumbnailGenerator
import com.tucavr.filebrowser.TrackInfo
import com.tucavr.history.formatDurationMs
import com.tucavr.history.isResumable
import com.tucavr.navigation.PlaybackSource
import com.tucavr.screens.ScreenFormatCatalog
import com.tucavr.screens.formatFileSize
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

/**
 * Card of [ContextRailView] with the details of the selected file: thumbnail, metadata, tracks
 * and the play buttons. The rail builds a new card each time it rebuilds its content, and owns the
 * job that [loadMetadata] returns so it can cancel it on the next rebuild.
 */
@SuppressLint("ViewConstructor")
internal class FileDetailCard(
    context: Context,
    private val activity: VRActivity,
    private val scope: CoroutineScope,
    private val detail: ContextRailView.FileDetailData,
    private val thumbnailLoader: RailThumbnailLoader,
    private val onClose: () -> Unit,
) : LinearLayout(context) {
    private val metaRowsContainer = LinearLayout(context).apply { orientation = VERTICAL }
    private val tracksList = LinearLayout(context).apply { orientation = VERTICAL }
    private val tracksSection = buildTracksSection()

    init {
        orientation = VERTICAL
        val pad = VoidTheme.dpToPx(context, 16f)
        setPadding(pad, pad, pad, pad)
        background =
            GradientDrawable().apply {
                setColor(VoidTheme.colorSurfaceAlt)
                cornerRadius = VoidTheme.dp(context, VoidTheme.cornerRadiusDp)
                setStroke(VoidTheme.dpToPx(context, VoidTheme.borderWidthDp), VoidTheme.colorBorder)
            }
        layoutParams =
            LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )

        addView(buildHeader())
        addView(buildThumbnail())
        addView(buildFileName())
        addView(buildMetadataColumn())
        addView(buildActionButtons())
    }

    private fun buildHeader(): View {
        val headerRow =
            LinearLayout(context).apply {
                orientation = HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                layoutParams =
                    LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 12f)
                    }
            }
        val headerTitle =
            TextView(context).apply {
                text = context.getString(R.string.context_rail_file_details)
                typeface = VoidTheme.typefaceTitle
                textSize = 18f
                setTextColor(VoidTheme.colorAccent)
                layoutParams = LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            }
        val btnClose =
            VoidButton(context, VoidButtonStyle.SECONDARY, isCompact = true).apply {
                text = "✕"
                textSize = 13f
                setOnClickListener {
                    onClose()
                }
            }
        headerRow.addView(headerTitle)
        headerRow.addView(btnClose)
        return headerRow
    }

    private fun buildThumbnail(): View {
        val thumbFrame =
            FrameLayout(context).apply {
                layoutParams =
                    LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        VoidTheme.dpToPx(context, 180f),
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 12f)
                    }
                background =
                    GradientDrawable().apply {
                        setColor(VoidTheme.colorBackground)
                        cornerRadius = VoidTheme.dp(context, VoidTheme.cornerRadiusDp)
                    }
                clipToOutline = true
            }

        val thumbView =
            ImageView(context).apply {
                layoutParams =
                    FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.MATCH_PARENT,
                    )
                scaleType = ImageView.ScaleType.CENTER_CROP
                val fallbackRes =
                    when (detail.entry.type) {
                        MediaType.IMAGE -> R.drawable.ic_image
                        MediaType.AUDIO -> R.drawable.ic_audio
                        else -> R.drawable.ic_movie
                    }
                setImageResource(fallbackRes)
                setColorFilter(VoidTheme.colorTextSecondary)
            }
        thumbFrame.addView(thumbView)

        thumbnailLoader.loadThumbnail(detail.source, thumbView, detail.entry)
        return thumbFrame
    }

    private fun buildFileName(): View =
        TextView(context).apply {
            text = detail.entry.name
            typeface = VoidTheme.typefaceBody
            textSize = 16f
            setTextColor(VoidTheme.colorText)
            maxLines = 2
            ellipsize = android.text.TextUtils.TruncateAt.END
            val bottomPad = VoidTheme.dpToPx(context, 10f)
            setPadding(0, 0, 0, bottomPad)
        }

    private fun buildMetadataColumn(): View {
        val metaColumn =
            LinearLayout(context).apply {
                orientation = VERTICAL
                val bottomPad = VoidTheme.dpToPx(context, 14f)
                setPadding(0, 0, 0, bottomPad)
            }

        if (detail.entry.sizeBytes > 0L) {
            metaColumn.addView(
                buildMetaRow(R.string.file_detail_label_size, formatFileSize(context, detail.entry.sizeBytes)),
            )
        }

        if (detail.entry.format3DHint != Format3DType.FLAT_2D) {
            val format3dText =
                when (detail.entry.format3DHint) {
                    Format3DType.SBS -> "3D SBS"
                    Format3DType.OU -> "3D OU"
                    Format3DType.VR_180 -> "180° VR"
                    Format3DType.VR_360 -> "360° VR"
                    Format3DType.FLAT_2D -> ""
                }
            metaColumn.addView(buildMetaRow(R.string.file_detail_label_format3d, format3dText, isAccent = true))
        }

        metaColumn.addView(metaRowsContainer)
        metaColumn.addView(tracksSection)
        return metaColumn
    }

    private fun buildMetaRow(
        labelRes: Int,
        value: String,
        isAccent: Boolean = false,
    ): View =
        TextView(context).apply {
            text = context.getString(R.string.file_detail_row_format, context.getString(labelRes), value)
            typeface = VoidTheme.typefaceMono
            textSize = 13f
            setTextColor(if (isAccent) VoidTheme.colorAccent else VoidTheme.colorTextSecondary)
            val bPad = VoidTheme.dpToPx(context, 2f)
            setPadding(0, 0, 0, bPad)
        }

    private fun buildTracksSection(): View {
        val section =
            LinearLayout(context).apply {
                orientation = VERTICAL
                val topPad = VoidTheme.dpToPx(context, 8f)
                setPadding(0, topPad, 0, 0)
                visibility = View.GONE
            }
        val tracksTitle =
            TextView(context).apply {
                text = context.getString(R.string.file_detail_section_tracks)
                typeface = VoidTheme.typefaceTitle
                textSize = 14f
                setTextColor(VoidTheme.colorAccent)
                val bPad = VoidTheme.dpToPx(context, 4f)
                setPadding(0, 0, 0, bPad)
            }
        section.addView(tracksTitle)
        section.addView(tracksList)
        return section
    }

    /** Shows the cached summary first, then the full metadata, which is read from the file on a cache miss. */
    fun loadMetadata(): Job =
        scope.launch {
            val summary =
                withContext(Dispatchers.IO) {
                    MediaMetadataReader.readCachedSummary(context, detail.source)
                }
            if (summary != null) {
                updateMetadataViews(
                    videoWidth = summary.videoWidth,
                    videoHeight = summary.videoHeight,
                    durationMs = summary.durationMs,
                    container = summary.containerLong.ifEmpty { summary.container },
                    bitRate = summary.bitRate,
                    videoCodec = summary.videoCodec,
                    format3dIndex = summary.format3dIndex,
                )
            }

            val fullMeta =
                withContext(Dispatchers.IO) {
                    MediaMetadataReader.read(activity, detail.source)
                }
            if (fullMeta != null) {
                val video = fullMeta.videoTracks.firstOrNull()
                updateMetadataViews(
                    videoWidth = video?.width ?: 0,
                    videoHeight = video?.height ?: 0,
                    durationMs = fullMeta.durationMs,
                    container = fullMeta.containerLong.ifEmpty { fullMeta.container },
                    bitRate = fullMeta.bitRate,
                    videoCodec = video?.codec ?: "",
                    format3dIndex = fullMeta.format3dIndex,
                )
                updateTrackViews(fullMeta.audioTracks, fullMeta.subtitleTracks)
            }
        }

    private fun updateMetadataViews(
        videoWidth: Int,
        videoHeight: Int,
        durationMs: Long,
        container: String,
        bitRate: Long,
        videoCodec: String,
        format3dIndex: Int,
    ) {
        metaRowsContainer.removeAllViews()

        fun addMetaRow(
            labelRes: Int,
            value: String,
            isAccent: Boolean = false,
        ) {
            if (value.isBlank()) return
            metaRowsContainer.addView(buildMetaRow(labelRes, value, isAccent))
        }

        if (videoWidth > 0 && videoHeight > 0) {
            addMetaRow(R.string.file_detail_label_resolution, "$videoWidth×$videoHeight")
        }
        if (durationMs > 0) {
            addMetaRow(R.string.file_detail_label_duration, formatDurationMs(durationMs))
        }
        if (container.isNotBlank()) {
            addMetaRow(R.string.file_detail_label_container, container)
        }
        if (bitRate > 0) {
            val mbps = bitRate / 1_000_000.0
            addMetaRow(
                R.string.file_detail_label_bitrate,
                context.getString(R.string.file_detail_value_bitrate_format, mbps),
            )
        }
        if (videoCodec.isNotBlank()) {
            val status = CodecCapabilityManager.getStatus(videoCodec)
            val hwBadge =
                when {
                    status.isHardwareAccelerated -> " [HW]"
                    status is CodecSupportStatus.SoftwareOnly -> " [SW]"
                    else -> ""
                }
            addMetaRow(R.string.file_detail_label_video_codec, "${videoCodec.uppercase()}$hwBadge")
        }
        if (format3dIndex > 0 && ScreenFormatCatalog.isValid(format3dIndex)) {
            val modeName = context.getString(ScreenFormatCatalog.getLabelResId(format3dIndex))
            addMetaRow(R.string.file_detail_label_format3d, modeName, isAccent = true)
        }
    }

    private fun updateTrackViews(
        audioTracks: List<TrackInfo>,
        subtitleTracks: List<TrackInfo>,
    ) {
        if (audioTracks.isEmpty() && subtitleTracks.isEmpty()) return
        tracksList.removeAllViews()

        fun addTrackRow(text: String) {
            tracksList.addView(
                TextView(context).apply {
                    this.text = text
                    typeface = VoidTheme.typefaceMono
                    textSize = 12f
                    setTextColor(VoidTheme.colorTextSecondary)
                    val bPad = VoidTheme.dpToPx(context, 2f)
                    setPadding(0, 0, 0, bPad)
                },
            )
        }

        audioTracks.forEach { track ->
            addTrackRow(
                context.getString(
                    R.string.file_detail_track_audio_format,
                    track.ordinal + 1,
                    ContextRailView.formatAudioTrack(context, track),
                ),
            )
        }
        subtitleTracks.forEach { track ->
            addTrackRow(
                context.getString(
                    R.string.file_detail_track_subtitle_format,
                    track.ordinal + 1,
                    ContextRailView.formatSubtitleTrack(context, track),
                ),
            )
        }
        tracksSection.visibility = View.VISIBLE
    }

    private fun buildActionButtons(): View {
        val buttonColumn =
            LinearLayout(context).apply {
                orientation = VERTICAL
                layoutParams =
                    LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    )
            }

        val btnPlayResume =
            VoidButton(context, VoidButtonStyle.PRIMARY).apply {
                setIcon(R.drawable.ic_play_arrow)
                text = context.getString(R.string.file_detail_btn_play)
                textSize = 15f
                minHeight = VoidTheme.dpToPx(context, 48f)
                layoutParams =
                    LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(context, 8f)
                    }
                setOnClickListener { closeAndPlay(resumeAtMs = null) }
            }
        buttonColumn.addView(btnPlayResume)

        val btnFromStart =
            VoidButton(context, VoidButtonStyle.SECONDARY).apply {
                setIcon(R.drawable.ic_browser_refresh)
                text = context.getString(R.string.context_rail_btn_from_start)
                textSize = 14f
                minHeight = VoidTheme.dpToPx(context, 44f)
                layoutParams =
                    LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    )
                setOnClickListener { closeAndPlay(resumeAtMs = 0L) }
            }
        buttonColumn.addView(btnFromStart)

        if (detail.source !is PlaybackSource.LocalFile) {
            buttonColumn.addView(buildDownloadButton())
        }

        offerResume(btnPlayResume)
        return buttonColumn
    }

    private fun buildDownloadButton(): View =
        VoidButton(context, VoidButtonStyle.SECONDARY).apply {
            setIcon(R.drawable.ic_download)
            text = context.getString(R.string.file_detail_btn_download)
            textSize = 14f
            minHeight = VoidTheme.dpToPx(context, 44f)
            layoutParams =
                LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply {
                    topMargin = VoidTheme.dpToPx(context, 8f)
                }
            setOnClickListener { startDownload(this) }
        }

    private fun startDownload(button: VoidButton) {
        button.isEnabled = false
        scope.launch {
            val result =
                DownloadRepository(activity.applicationContext)
                    .enqueue(detail.source, detail.entry.name, detail.entry.sizeBytes)
            val message =
                when (result.exceptionOrNull()) {
                    null -> context.getString(R.string.download_started_toast, detail.entry.name)
                    is InsufficientSpaceException -> context.getString(R.string.download_error_insufficient_space)
                    else -> context.getString(R.string.download_error_start_failed)
                }
            Toast.makeText(activity, message, Toast.LENGTH_SHORT).show()
            button.isEnabled = result.isFailure
        }
    }

    private fun offerResume(btnPlayResume: VoidButton) {
        scope.launch {
            val existing =
                withContext(Dispatchers.IO) {
                    activity.historyTracker.findExisting(detail.source)
                }
            if (existing != null && existing.isResumable()) {
                val resumeTime = formatDurationMs(existing.positionMs)
                btnPlayResume.text = context.getString(R.string.history_resume_prompt_btn_resume_format, resumeTime)
                btnPlayResume.setOnClickListener { closeAndPlay(resumeAtMs = existing.positionMs) }
            }
        }
    }

    private fun closeAndPlay(resumeAtMs: Long?) {
        onClose()
        detail.onPlay(resumeAtMs)
        activity.requestUiPanelHidden()
    }
}

/**
 * Loads the thumbnail of both cards of [ContextRailView]. The rail shares one instance between
 * them, so a slow load is dropped once another source has been requested.
 */
internal class RailThumbnailLoader(
    private val context: Context,
    private val activity: VRActivity,
    private val scope: CoroutineScope,
) {
    private var lastLoadedSourceKey: String? = null

    fun loadThumbnail(
        source: PlaybackSource,
        imageView: ImageView,
        mediaEntry: MediaEntry? = null,
    ) {
        val key =
            when (source) {
                is PlaybackSource.LocalFile -> source.path
                is PlaybackSource.Http -> source.url
                is PlaybackSource.Smb -> "${source.server.host}:${source.path}"
                is PlaybackSource.Ftp -> "${source.server.host}:${source.path}"
                is PlaybackSource.Sftp -> "${source.server.host}:${source.path}"
                is PlaybackSource.Nfs -> "${source.server.host}:${source.path}"
                is PlaybackSource.Dlna -> source.url
                is PlaybackSource.Webdav -> "${source.server.host}:${source.path}"
            }
        lastLoadedSourceKey = key

        scope.launch {
            val bitmap: Bitmap? =
                withContext(Dispatchers.IO) {
                    try {
                        when (source) {
                            is PlaybackSource.LocalFile -> {
                                val file = File(source.path)
                                if (file.exists()) {
                                    val entry =
                                        mediaEntry ?: run {
                                            val size = if (source.sizeBytes > 0L) source.sizeBytes else file.length()
                                            val detectedType =
                                                com.tucavr.filebrowser.mediaTypeForExtension(file.extension)
                                                    ?: MediaType.VIDEO
                                            MediaEntry(
                                                name = file.name,
                                                path = file.absolutePath,
                                                sizeBytes = size,
                                                lastModified = file.lastModified(),
                                                type = detectedType,
                                            )
                                        }
                                    ThumbnailGenerator.getThumbnail(context, entry)
                                } else {
                                    null
                                }
                            }
                            is PlaybackSource.Smb,
                            is PlaybackSource.Ftp,
                            is PlaybackSource.Sftp,
                            is PlaybackSource.Nfs,
                            is PlaybackSource.Webdav,
                            -> {
                                NetworkThumbnailGenerator.getThumbnail(context, activity, source)
                            }
                            else -> null
                        }
                    } catch (e: Exception) {
                        null
                    }
                }

            if (bitmap != null && lastLoadedSourceKey == key) {
                imageView.clearColorFilter()
                imageView.setImageBitmap(bitmap)
            }
        }
    }
}
