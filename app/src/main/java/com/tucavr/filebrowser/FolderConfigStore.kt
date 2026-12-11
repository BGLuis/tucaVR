package com.tucavr.filebrowser

import android.content.Context
import android.content.SharedPreferences
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap

enum class ViewMode {
    LIST,
    GRID,
}

data class FolderConfig(
    val sortBy: SortBy = SortBy.NAME,
    val ascending: Boolean = true,
    val viewMode: ViewMode = ViewMode.GRID,
)

/**
 * Persists display settings (Grid/List mode and sort order) globally and per-folder
 * (mirrored in `SharedPreferences` and, for local directories, in `.vrplayer_folder_config.json`).
 *
 * Uses an in-memory cache and skips local `java.io.File` I/O for URI-schemed paths (`smb://`,
 * `ftp://`, `sftp://`, `nfs://`, `webdav://`), moving local disk reads/writes off the UI thread.
 */
class FolderConfigStore internal constructor(
    private val prefs: SharedPreferences,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val localFileReader: (String) -> FolderConfig? = { path ->
        val localConfigFile = File(path, CONFIG_FILENAME)
        if (localConfigFile.exists() && localConfigFile.canRead()) {
            readFromFile(localConfigFile)
        } else {
            null
        }
    },
    private val localFileWriter: (String, String) -> Unit = { path, jsonStr ->
        try {
            val dir = File(path)
            if (dir.exists() && dir.isDirectory && dir.canWrite()) {
                File(dir, CONFIG_FILENAME).writeText(jsonStr)
            }
        } catch (_: Exception) {
            // Read-only folders are non-fatal; SharedPreferences already persisted the config.
        }
    },
) {
    constructor(context: Context) : this(
        prefs = (context.applicationContext ?: context).getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE),
    )

    private val ioScope = CoroutineScope(SupervisorJob() + ioDispatcher)
    private val memoryCache = ConcurrentHashMap<String, FolderConfig>()

    @Volatile
    private var cachedGlobalConfig: FolderConfig? = null

    companion object {
        const val CONFIG_FILENAME = ".vrplayer_folder_config.json"
        private const val PREFS_NAME = "vrplayer_folder_configs"
        private const val KEY_GLOBAL_SORT_BY = "global_sort_by"
        private const val KEY_GLOBAL_ASCENDING = "global_ascending"
        private const val KEY_GLOBAL_VIEW_MODE = "global_view_mode"

        @Volatile
        private var instance: FolderConfigStore? = null

        fun getInstance(context: Context): FolderConfigStore {
            instance?.let { return it }
            val appContext = context.applicationContext ?: context
            return synchronized(this) {
                instance ?: FolderConfigStore(appContext).also { instance = it }
            }
        }

        internal fun isLocalPath(folderPath: String): Boolean = !folderPath.contains("://") && folderPath.startsWith("/")

        internal fun readFromFile(file: File): FolderConfig? {
            return try {
                parseJson(file.readText())
            } catch (_: Exception) {
                null
            }
        }

        internal fun parseJson(jsonStr: String): FolderConfig? {
            if (!jsonStr.contains("{") || !jsonStr.contains("}")) return null

            val sortByStr = Regex("\"sortBy\"\\s*:\\s*\"([A-Za-z_]+)\"").find(jsonStr)?.groupValues?.get(1)
            val ascendingStr = Regex("\"ascending\"\\s*:\\s*(true|false)").find(jsonStr)?.groupValues?.get(1)
            val viewModeStr = Regex("\"viewMode\"\\s*:\\s*\"([A-Za-z_]+)\"").find(jsonStr)?.groupValues?.get(1)

            val sortBy = sortByStr?.let { runCatching { SortBy.valueOf(it) }.getOrNull() } ?: SortBy.NAME
            val ascending = ascendingStr?.toBooleanStrictOrNull() ?: true
            val viewMode = viewModeStr?.let { runCatching { ViewMode.valueOf(it) }.getOrNull() } ?: ViewMode.GRID

            return FolderConfig(sortBy, ascending, viewMode)
        }

        internal fun toJson(config: FolderConfig): String {
            return """{"sortBy":"${config.sortBy.name}","ascending":${config.ascending},"viewMode":"${config.viewMode.name}"}"""
        }
    }

    fun getGlobalConfig(): FolderConfig {
        cachedGlobalConfig?.let { return it }
        val sortName = prefs.getString(KEY_GLOBAL_SORT_BY, SortBy.NAME.name) ?: SortBy.NAME.name
        val ascending = prefs.getBoolean(KEY_GLOBAL_ASCENDING, true)
        val viewModeName = prefs.getString(KEY_GLOBAL_VIEW_MODE, ViewMode.GRID.name) ?: ViewMode.GRID.name

        val sortBy = runCatching { SortBy.valueOf(sortName) }.getOrDefault(SortBy.NAME)
        val viewMode = runCatching { ViewMode.valueOf(viewModeName) }.getOrDefault(ViewMode.GRID)

        return FolderConfig(sortBy, ascending, viewMode).also { cachedGlobalConfig = it }
    }

    fun saveGlobalConfig(config: FolderConfig) {
        cachedGlobalConfig = config
        prefs.edit()
            .putString(KEY_GLOBAL_SORT_BY, config.sortBy.name)
            .putBoolean(KEY_GLOBAL_ASCENDING, config.ascending)
            .putString(KEY_GLOBAL_VIEW_MODE, config.viewMode.name)
            .apply()
    }

    /**
     * Returns the cached folder configuration without blocking on local `java.io.File` I/O.
     * For uncached local folders that may carry a `.vrplayer_folder_config.json` sidecar,
     * call [loadConfigFor] from a coroutine.
     */
    fun getConfigFor(folderPath: String?): FolderConfig {
        if (folderPath.isNullOrBlank()) {
            return getGlobalConfig()
        }

        memoryCache[folderPath]?.let { return it }

        val cacheKey = "folder_" + sha256(folderPath)
        val cachedJson = prefs.getString(cacheKey, null)
        if (cachedJson != null) {
            val fromCache = parseJson(cachedJson)
            if (fromCache != null) {
                memoryCache[folderPath] = fromCache
                return fromCache
            }
        }

        return getGlobalConfig()
    }

    /**
     * Resolves the folder configuration, reading `.vrplayer_folder_config.json` on [ioDispatcher]
     * only for local paths when not already cached.
     */
    suspend fun loadConfigFor(folderPath: String?): FolderConfig {
        if (folderPath.isNullOrBlank()) {
            return getGlobalConfig()
        }

        memoryCache[folderPath]?.let { return it }

        val cacheKey = "folder_" + sha256(folderPath)
        val cachedJson = prefs.getString(cacheKey, null)
        if (cachedJson != null) {
            val fromCache = parseJson(cachedJson)
            if (fromCache != null) {
                memoryCache[folderPath] = fromCache
                return fromCache
            }
        }

        if (isLocalPath(folderPath)) {
            val fromFile = withContext(ioDispatcher) { localFileReader(folderPath) }
            if (fromFile != null) {
                memoryCache[folderPath] = fromFile
                prefs.edit().putString(cacheKey, toJson(fromFile)).apply()
                return fromFile
            }
        }

        return getGlobalConfig()
    }

    /**
     * Updates the in-memory cache and `SharedPreferences`, then writes `.vrplayer_folder_config.json`
     * asynchronously on [ioDispatcher] for local paths.
     */
    fun saveConfigFor(
        folderPath: String?,
        config: FolderConfig,
    ) {
        if (folderPath.isNullOrBlank()) {
            saveGlobalConfig(config)
            return
        }

        memoryCache[folderPath] = config
        val jsonStr = toJson(config)
        val cacheKey = "folder_" + sha256(folderPath)
        prefs.edit().putString(cacheKey, jsonStr).apply()

        if (isLocalPath(folderPath)) {
            ioScope.launch {
                localFileWriter(folderPath, jsonStr)
            }
        }
    }

    internal fun readFromFile(file: File): FolderConfig? = FolderConfigStore.readFromFile(file)

    internal fun parseJson(jsonStr: String): FolderConfig? = FolderConfigStore.parseJson(jsonStr)

    internal fun toJson(config: FolderConfig): String = FolderConfigStore.toJson(config)

    private fun sha256(input: String): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(input.toByteArray())
        return digest.joinToString("") { "%02x".format(it) }
    }
}
