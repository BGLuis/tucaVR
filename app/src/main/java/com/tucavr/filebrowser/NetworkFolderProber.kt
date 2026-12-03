package com.tucavr.filebrowser

import android.content.Context
import com.tucavr.history.AppDatabase
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext

/**
 * Prunes empty network folders using recursive Rust folder scans
 * (`rust/protocols/src/folder_scan.rs`) backed by Room (`folder_media_status`)
 * and a bounded in-memory lookup cache to avoid redundant SQLite queries.
 */
object NetworkFolderProber : FolderCache {
    private val defaultImpl = FolderProberImpl()

    suspend fun pruneEmptyFolders(
        context: Context,
        sourceKind: String,
        entries: List<MediaEntry>,
        folderKeyFor: (MediaEntry) -> String,
        scanFnFor: (MediaEntry) -> suspend () -> String,
    ): List<MediaEntry> = defaultImpl.pruneEmptyFolders(context, sourceKind, entries, folderKeyFor, scanFnFor)

    override suspend fun pruneCachedEmptyFolders(
        context: Context,
        entries: List<MediaEntry>,
        folderKeyFor: (MediaEntry) -> String,
    ): List<MediaEntry> = defaultImpl.pruneCachedEmptyFolders(context, entries, folderKeyFor)

    override suspend fun probeUncachedFoldersProgressive(
        context: Context,
        sourceKind: String,
        entries: List<MediaEntry>,
        folderKeyFor: (MediaEntry) -> String,
        scanFnFor: (MediaEntry) -> suspend () -> String,
        onFolderEmpty: suspend (emptyPath: String) -> Unit,
    ) = defaultImpl.probeUncachedFoldersProgressive(context, sourceKind, entries, folderKeyFor, scanFnFor, onFolderEmpty)

    override suspend fun invalidateFolders(
        context: Context,
        folderKeys: List<String>,
    ) = defaultImpl.invalidateFolders(context, folderKeys)

    suspend fun resolveFolderHasMedia(
        context: Context,
        sourceKind: String,
        folderKey: String,
        scanFn: suspend () -> String,
    ): Boolean = defaultImpl.resolveFolderHasMedia(context, sourceKind, folderKey, scanFn)

    // "1\t1" (has_media\tcompleted_fully) -> (true, true); "ERROR:..."/null/malformed -> null
    // (treated as scan failure, never cached as confirmed empty). Pure JVM helper.
    internal fun parseWire(wire: String?): Pair<Boolean, Boolean>? {
        if (wire == null || wire.startsWith("ERROR:")) return null
        val parts = wire.split("\t")
        if (parts.size != 2) return null
        val hasMedia =
            when (parts[0]) {
                "1" -> true
                "0" -> false
                else -> return null
            }
        val completedFully =
            when (parts[1]) {
                "1" -> true
                "0" -> false
                else -> return null
            }
        return hasMedia to completedFully
    }
}

internal class FolderProberImpl(
    private val daoProvider: (Context) -> FolderMediaStatusDao = { AppDatabase.getInstance(it).folderMediaStatusDao() },
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val nowMs: () -> Long = { System.currentTimeMillis() },
) : FolderCache {
    companion object {
        private const val QUERY_CHUNK_SIZE = 500
        private const val TTL_FRESH_MS = 24L * 60 * 60 * 1000
        private const val TTL_TIMED_OUT_MS = 60L * 60 * 1000
        private const val MISS_CACHE_TTL_MS = 5_000L
        private const val MAX_MEMORY_CACHE_SIZE = 1_000
    }

    // Current-folder concurrency limit (lightweight name-only scans).
    private val activeFolderSemaphore = Semaphore(3)

    // Background revalidation concurrency limit so revalidations do not compete with active browsing.
    private val backgroundRevalidationSemaphore = Semaphore(1)
    private val backgroundScope = CoroutineScope(SupervisorJob() + ioDispatcher)

    private val cacheLock = Any()
    private val statusMemoryCache =
        object : LinkedHashMap<String, FolderMediaStatus>(256, 0.75f, true) {
            override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, FolderMediaStatus>?): Boolean {
                return size > MAX_MEMORY_CACHE_SIZE
            }
        }
    private val recentMisses =
        object : LinkedHashMap<String, Long>(256, 0.75f, true) {
            override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, Long>?): Boolean {
                return size > MAX_MEMORY_CACHE_SIZE
            }
        }

    suspend fun pruneEmptyFolders(
        context: Context,
        sourceKind: String,
        entries: List<MediaEntry>,
        folderKeyFor: (MediaEntry) -> String,
        scanFnFor: (MediaEntry) -> suspend () -> String,
    ): List<MediaEntry> =
        coroutineScope {
            val directories = entries.filter { it.type == MediaType.DIRECTORY }
            if (directories.isEmpty()) return@coroutineScope entries

            val dao = daoProvider(context)
            val keys = directories.map(folderKeyFor).distinct()
            val cachedByKey = fetchStatusesBatch(dao, keys)

            val hasMediaByPath =
                directories
                    .map { entry ->
                        async {
                            val key = folderKeyFor(entry)
                            val cached = cachedByKey[key]
                            val hasMedia =
                                if (cached != null) {
                                    val ttl = if (cached.scanCompletedFully) TTL_FRESH_MS else TTL_TIMED_OUT_MS
                                    if (nowMs() - cached.lastCheckedAt >= ttl) {
                                        revalidateInBackground(context, sourceKind, key, scanFnFor(entry))
                                    }
                                    cached.hasPlayableMedia
                                } else {
                                    activeFolderSemaphore.withPermit {
                                        getMemoryCachedStatus(key)?.hasPlayableMedia
                                            ?: scanAndCache(context, sourceKind, key, scanFnFor(entry))
                                    }
                                }
                            entry.path to hasMedia
                        }
                    }
                    .awaitAll()
                    .toMap()

            entries.filter { it.type != MediaType.DIRECTORY || hasMediaByPath[it.path] != false }
        }

    override suspend fun pruneCachedEmptyFolders(
        context: Context,
        entries: List<MediaEntry>,
        folderKeyFor: (MediaEntry) -> String,
    ): List<MediaEntry> =
        withContext(ioDispatcher) {
            val directories = entries.filter { it.type == MediaType.DIRECTORY }
            if (directories.isEmpty()) return@withContext entries

            val dao = daoProvider(context)
            val keys = directories.map(folderKeyFor).distinct()
            val cachedByKey = fetchStatusesBatch(dao, keys)

            val emptyFolderPaths =
                directories
                    .filter { entry ->
                        val cached = cachedByKey[folderKeyFor(entry)]
                        cached != null && !cached.hasPlayableMedia
                    }.map { it.path }
                    .toSet()

            if (emptyFolderPaths.isEmpty()) entries else entries.filterNot { it.path in emptyFolderPaths }
        }

    override suspend fun probeUncachedFoldersProgressive(
        context: Context,
        sourceKind: String,
        entries: List<MediaEntry>,
        folderKeyFor: (MediaEntry) -> String,
        scanFnFor: (MediaEntry) -> suspend () -> String,
        onFolderEmpty: suspend (emptyPath: String) -> Unit,
    ) = coroutineScope {
        val directories = entries.filter { it.type == MediaType.DIRECTORY }
        if (directories.isEmpty()) return@coroutineScope

        val dao = daoProvider(context)
        val keys = directories.map(folderKeyFor).distinct()
        val cachedByKey = withContext(ioDispatcher) { loadCachedOrFetchMissing(dao, keys) }

        for (entry in directories) {
            val folderKey = folderKeyFor(entry)
            val cached = cachedByKey[folderKey]
            if (cached != null) {
                val ttl = if (cached.scanCompletedFully) TTL_FRESH_MS else TTL_TIMED_OUT_MS
                val isStale = nowMs() - cached.lastCheckedAt >= ttl
                if (isStale) {
                    revalidateInBackground(context, sourceKind, folderKey, scanFnFor(entry))
                }
            } else {
                launch {
                    val hasMedia =
                        activeFolderSemaphore.withPermit {
                            getMemoryCachedStatus(folderKey)?.hasPlayableMedia
                                ?: scanAndCache(context, sourceKind, folderKey, scanFnFor(entry))
                        }
                    if (!hasMedia) {
                        onFolderEmpty(entry.path)
                    }
                }
            }
        }
    }

    // Chunked to stay under SQLite's bound-variable limit.
    override suspend fun invalidateFolders(
        context: Context,
        folderKeys: List<String>,
    ) = withContext(ioDispatcher) {
        if (folderKeys.isEmpty()) return@withContext
        synchronized(cacheLock) {
            folderKeys.forEach { key ->
                statusMemoryCache.remove(key)
                recentMisses.remove(key)
            }
        }
        val dao = daoProvider(context)
        folderKeys.chunked(QUERY_CHUNK_SIZE).forEach { dao.deleteByKeys(it) }
    }

    suspend fun resolveFolderHasMedia(
        context: Context,
        sourceKind: String,
        folderKey: String,
        scanFn: suspend () -> String,
    ): Boolean {
        val dao = daoProvider(context)
        val cached =
            getMemoryCachedStatus(folderKey) ?: withContext(ioDispatcher) { dao.find(folderKey) }?.also {
                putMemoryCachedStatus(it)
            }

        if (cached != null) {
            val ttl = if (cached.scanCompletedFully) TTL_FRESH_MS else TTL_TIMED_OUT_MS
            val isStale = nowMs() - cached.lastCheckedAt >= ttl
            if (isStale) {
                revalidateInBackground(context, sourceKind, folderKey, scanFn)
            }
            return cached.hasPlayableMedia
        }

        return activeFolderSemaphore.withPermit {
            getMemoryCachedStatus(folderKey)?.let { return@withPermit it.hasPlayableMedia }
            scanAndCache(context, sourceKind, folderKey, scanFn)
        }
    }

    private suspend fun fetchStatusesBatch(
        dao: FolderMediaStatusDao,
        keys: List<String>,
    ): Map<String, FolderMediaStatus> {
        if (keys.isEmpty()) return emptyMap()
        val result = HashMap<String, FolderMediaStatus>(keys.size)
        keys.chunked(QUERY_CHUNK_SIZE).forEach { chunk ->
            dao.findByKeys(chunk).forEach { status ->
                result[status.folderKey] = status
            }
        }
        val timestamp = nowMs()
        synchronized(cacheLock) {
            for (key in keys) {
                val status = result[key]
                if (status != null) {
                    statusMemoryCache[key] = status
                    recentMisses.remove(key)
                } else {
                    statusMemoryCache.remove(key)
                    recentMisses[key] = timestamp
                }
            }
        }
        return result
    }

    private suspend fun loadCachedOrFetchMissing(
        dao: FolderMediaStatusDao,
        keys: List<String>,
    ): Map<String, FolderMediaStatus> {
        if (keys.isEmpty()) return emptyMap()
        val now = nowMs()
        val resolved = HashMap<String, FolderMediaStatus>(keys.size)
        val toQuery = mutableListOf<String>()

        synchronized(cacheLock) {
            for (key in keys) {
                val hit = statusMemoryCache[key]
                if (hit != null) {
                    resolved[key] = hit
                } else {
                    val missAt = recentMisses[key]
                    if (missAt == null || now - missAt >= MISS_CACHE_TTL_MS) {
                        toQuery.add(key)
                    }
                }
            }
        }

        if (toQuery.isNotEmpty()) {
            resolved.putAll(fetchStatusesBatch(dao, toQuery))
        }
        return resolved
    }

    private fun getMemoryCachedStatus(folderKey: String): FolderMediaStatus? =
        synchronized(cacheLock) {
            statusMemoryCache[folderKey]
        }

    private fun putMemoryCachedStatus(entry: FolderMediaStatus) {
        synchronized(cacheLock) {
            statusMemoryCache[entry.folderKey] = entry
            recentMisses.remove(entry.folderKey)
        }
    }

    private fun revalidateInBackground(
        context: Context,
        sourceKind: String,
        folderKey: String,
        scanFn: suspend () -> String,
    ) {
        backgroundScope.launch {
            backgroundRevalidationSemaphore.withPermit {
                scanAndCache(context, sourceKind, folderKey, scanFn)
            }
        }
    }

    private suspend fun scanAndCache(
        context: Context,
        sourceKind: String,
        folderKey: String,
        scanFn: suspend () -> String,
    ): Boolean {
        val wire = withContext(ioDispatcher) { runCatching { scanFn() }.getOrNull() }
        val (hasMedia, completedFully) = NetworkFolderProber.parseWire(wire) ?: (true to false)

        val entry =
            FolderMediaStatus(
                folderKey = folderKey,
                hasPlayableMedia = hasMedia,
                scanCompletedFully = completedFully,
                lastCheckedAt = nowMs(),
                sourceKind = sourceKind,
            )
        putMemoryCachedStatus(entry)
        runCatching { daoProvider(context).upsert(entry) }
        return hasMedia
    }
}
