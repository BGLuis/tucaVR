package com.tucavr.screens

import android.content.Context
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import androidx.recyclerview.widget.GridLayoutManager
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import com.tucavr.R
import com.tucavr.VRActivity
import com.tucavr.designsystem.VoidButton
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidPanelChrome
import com.tucavr.designsystem.VoidText
import com.tucavr.designsystem.VoidTheme
import com.tucavr.filebrowser.DateFilter
import com.tucavr.filebrowser.DirectoryNavigator
import com.tucavr.filebrowser.FolderConfig
import com.tucavr.filebrowser.FolderConfigStore
import com.tucavr.filebrowser.FolderSummary
import com.tucavr.filebrowser.Format3DFilter
import com.tucavr.filebrowser.LocalDirectoryLoader
import com.tucavr.filebrowser.MediaEntry
import com.tucavr.filebrowser.MediaFilterEngine
import com.tucavr.filebrowser.MediaMetadataReader
import com.tucavr.filebrowser.MediaType
import com.tucavr.filebrowser.MediaTypeFilter
import com.tucavr.filebrowser.ViewMode
import com.tucavr.filebrowser.sortMediaEntries
import com.tucavr.navigation.Destination
import com.tucavr.navigation.PlaybackSource
import com.tucavr.screens.adapters.FileAdapter
import com.tucavr.screens.components.MediaBrowserToolbar
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.launch
import java.io.File

/**
 * Tela de navegação de arquivos locais da biblioteca.
 * Inclui barra de pesquisa com debounce de 500ms, chips de filtro rápido, seletor de ordenação,
 * alternância entre Grade e Lista, configuração persistente por pasta (.vrplayer_folder_config.json),
 * mosaico de até 4 miniaturas em pastas, filtragem inteligente de pastas e reprodução direta com 1 toque.
 */
class LocalFilesScreen(
    private val context: Context,
    private val activity: VRActivity,
    private val host: ScreenHost,
    private val scope: CoroutineScope,
    private val dirNavigator: DirectoryNavigator,
    private val onNavigate: (Destination) -> Unit,
    private val onBack: () -> Unit,
    private val onPlayLocalVideo: (MediaEntry) -> Unit,
) {
    private val folderConfigStore = FolderConfigStore.getInstance(context)
    private var configLoadJob: kotlinx.coroutines.Job? = null
    private val localLoader =
        LocalDirectoryLoader(
            scope = scope,
            batchHistoryFor = { entries ->
                activity.historyTracker.findExistingForMediaEntries(entries) { entry ->
                    PlaybackSource.LocalFile(entry.path, entry.sizeBytes)
                }
            },
        )
    private var adapter: FileAdapter? = null
    private var recyclerView: RecyclerView? = null
    private var countLabel: android.widget.TextView? = null
    private var emptyContainer: LinearLayout? = null
    private var mediaToolbar: MediaBrowserToolbar? = null

    // Estados de filtro e busca
    private var searchQuery = ""
    private var currentTypeFilter = MediaTypeFilter.ALL
    private var currentFormat3DFilter = Format3DFilter.ALL
    private var currentDateFilter = DateFilter.ALL
    private var currentConfig = FolderConfig()

    // Cache de mídias brutas do diretório atual e resumos de subpastas
    private var cachedRawEntries: List<MediaEntry> = emptyList()
    private var hasLoadedCurrentDir = false
    private val folderSummaries = mutableMapOf<String, FolderSummary>()

    fun renderLocalFiles() {
        cancelPendingLoads()
        cachedRawEntries = emptyList()
        hasLoadedCurrentDir = false
        val currentDir = dirNavigator.currentPath
        currentConfig = folderConfigStore.getConfigFor(currentDir.absolutePath)

        val root = VoidPanelChrome.newRoot(context)

        // 1. Cabeçalho de Navegação
        root.addView(
            VoidPanelChrome.buildHeader(
                context,
                title = context.getString(R.string.browser_title_local_files),
                subtitle = currentDir.absolutePath,
                onBack = { exitScreen() },
            ),
        )

        // 2. Barra de Ferramentas Compartilhada (Busca + Ordenação + Visualização + Filtros)
        val toolbar =
            MediaBrowserToolbar(
                context = context,
                host = host,
                activity = activity,
                scope = scope,
                initialSortBy = currentConfig.sortBy,
                initialAscending = currentConfig.ascending,
                initialViewMode = currentConfig.viewMode,
                initialTypeFilter = currentTypeFilter,
                initialFormat3DFilter = currentFormat3DFilter,
                initialDateFilter = currentDateFilter,
                showDateFilter = true,
                onQueryChanged = { query ->
                    searchQuery = query
                    applyFiltersAndSort()
                },
                onSortChanged = { newSort, newAscending ->
                    currentConfig = currentConfig.copy(sortBy = newSort, ascending = newAscending)
                    folderConfigStore.saveConfigFor(currentDir.absolutePath, currentConfig)
                    applyFiltersAndSort()
                },
                onViewModeChanged = { nextMode ->
                    currentConfig = currentConfig.copy(viewMode = nextMode)
                    folderConfigStore.saveConfigFor(currentDir.absolutePath, currentConfig)
                    updateLayoutManager()
                    applyFiltersAndSort()
                },
                onFilterChanged = { newType, newFormat3D, newDate ->
                    currentTypeFilter = newType
                    currentFormat3DFilter = newFormat3D
                    currentDateFilter = newDate
                    applyFiltersAndSort()
                },
            )
        mediaToolbar = toolbar
        root.addView(toolbar)

        // 4. Contador de Resultados
        val counterView =
            VoidText.mono(context, "", sizeSp = 13f, secondary = true).apply {
                layoutParams =
                    LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).also {
                        it.bottomMargin = VoidTheme.dpToPx(context, 6f)
                    }
            }
        countLabel = counterView
        root.addView(counterView)

        // 5. Container de Lista/Grade
        val recycler =
            RecyclerView(context).apply {
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f)
                itemAnimator = null
            }
        recyclerView = recycler
        updateLayoutManager()

        val fileAdapter =
            FileAdapter(
                context = context,
                scope = scope,
                onUpClick = { exitScreen() },
                onDirectoryClick = { entry ->
                    dirNavigator.enter(File(entry.path))
                    mediaToolbar?.clearSearch()
                    searchQuery = ""
                    renderLocalFiles()
                },
                onVideoClick = { entry -> onPlayLocalVideo(entry) },
                onFileSelected = { entry ->
                    val source = PlaybackSource.LocalFile(entry.path, entry.sizeBytes)
                    host.showFileDetail(
                        entry = entry,
                        source = source,
                        onPlay = { resumeAtMs ->
                            if (entry.type == com.tucavr.filebrowser.MediaType.IMAGE) {
                                onPlayLocalVideo(entry)
                            } else {
                                activity.playFile(entry.path, entry.sizeBytes, resumeAtMs)
                                activity.requestUiPanelHidden()
                            }
                        },
                    )
                },
                contextRailHost = host,
                metadataBadgeLoader = { entry ->
                    MediaMetadataReader.readCachedSummary(context, PlaybackSource.LocalFile(entry.path, entry.sizeBytes))
                },
            )
        adapter = fileAdapter
        recycler.adapter = fileAdapter
        root.addView(recycler)

        // 6. Empty State View
        emptyContainer =
            LinearLayout(context).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f)
                visibility = View.GONE

                addView(
                    VoidText.body(context, context.getString(R.string.browser_empty_search), sizeSp = 16f, secondary = true).apply {
                        gravity = Gravity.CENTER
                    },
                )

                addView(
                    VoidButton(context, VoidButtonStyle.SECONDARY).apply {
                        text = context.getString(R.string.browser_btn_clear_filters)
                        textSize = 15f
                        minHeight = VoidTheme.dpToPx(context, 48f)
                        val padH = VoidTheme.dpToPx(context, 16f)
                        val padV = VoidTheme.dpToPx(context, 10f)
                        setPadding(padH, padV, padH, padV)
                        setOnClickListener {
                            mediaToolbar?.resetFilters()
                            searchQuery = ""
                            currentTypeFilter = MediaTypeFilter.ALL
                            currentFormat3DFilter = Format3DFilter.ALL
                            currentDateFilter = DateFilter.ALL
                            applyFiltersAndSort()
                        }
                    },
                    LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                        topMargin = VoidTheme.dpToPx(context, 12f)
                    },
                )
            }
        root.addView(emptyContainer)

        host.showScreen(root)
        loadFiles()
    }

    private fun updateLayoutManager() {
        val recycler = recyclerView ?: return
        if (currentConfig.viewMode == ViewMode.GRID) {
            val gridLayout =
                GridLayoutManager(context, 3).apply {
                    spanSizeLookup =
                        object : GridLayoutManager.SpanSizeLookup() {
                            override fun getSpanSize(position: Int): Int {
                                return if (position == 0 && dirNavigator.canGoBack()) 3 else 1
                            }
                        }
                }
            recycler.layoutManager = gridLayout
        } else {
            recycler.layoutManager = LinearLayoutManager(context)
        }
    }

    /** Loads entries from [DirectoryLister] with batch Room history immediately, then enriches folder summaries asynchronously. */
    fun loadFiles() {
        val dir = dirNavigator.currentPath
        configLoadJob?.cancel()
        configLoadJob =
            scope.launch {
                val diskConfig = folderConfigStore.loadConfigFor(dir.absolutePath)
                if (diskConfig != currentConfig) {
                    currentConfig = diskConfig
                    mediaToolbar?.setSort(diskConfig.sortBy, diskConfig.ascending)
                    mediaToolbar?.setViewMode(diskConfig.viewMode)
                    updateLayoutManager()
                    if (hasLoadedCurrentDir) {
                        applyFiltersAndSort()
                    }
                }
            }
        localLoader.loadDirectory(dir) { entries, summaries ->
            if (summaries.isNotEmpty()) {
                folderSummaries.putAll(summaries)
            }
            cachedRawEntries = entries
            hasLoadedCurrentDir = true
            applyFiltersAndSort()
        }
    }

    /** Aplica a busca, os filtros de tipo/3D/data com poda inteligente de pastas e ordenação. */
    private fun applyFiltersAndSort() {
        val currentAdapter = adapter ?: return
        val showUp = dirNavigator.canGoBack()

        val filtered =
            cachedRawEntries.filter { entry ->
                val summary = if (entry.type == MediaType.DIRECTORY) folderSummaries[entry.path] else null
                MediaFilterEngine.matchesFilter(
                    entry = entry,
                    query = searchQuery,
                    typeFilter = currentTypeFilter,
                    format3DFilter = currentFormat3DFilter,
                    dateFilter = currentDateFilter,
                    folderSummary = summary,
                )
            }

        val sorted = sortMediaEntries(filtered, currentConfig.sortBy, currentConfig.ascending)

        currentAdapter.submit(sorted, showUp, currentConfig.viewMode, searchQuery)

        // Atualização do contador de resultados e do empty state
        countLabel?.text =
            context.resources.getQuantityString(
                R.plurals.browser_results_count_format,
                cachedRawEntries.size,
                sorted.size,
                cachedRawEntries.size,
            )

        val isEmpty = sorted.isEmpty() && !showUp
        recyclerView?.visibility = if (isEmpty) View.GONE else View.VISIBLE
        emptyContainer?.visibility = if (isEmpty) View.VISIBLE else View.GONE
    }

    private fun cancelPendingLoads() {
        localLoader.cancel()
        configLoadJob?.cancel()
    }

    private fun exitScreen() {
        cancelPendingLoads()
        onBack()
    }

    fun handleBack(): Boolean {
        if (dirNavigator.canGoBack()) {
            dirNavigator.goBack()
            mediaToolbar?.clearSearch()
            searchQuery = ""
            renderLocalFiles()
            return true
        }
        cancelPendingLoads()
        return false
    }
}
