package com.tucavr.history

import android.content.Context
import com.tucavr.filebrowser.MediaEntry
import com.tucavr.navigation.PlaybackSource
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * T9.1-T9.3: ponto unico de escrita/leitura do historico de reproducao,
 * dono de [AppDatabase] + [PlaybackProgressThrottle]. Instanciado uma vez
 * por [com.tucavr.VRActivity] (mesmo ciclo de vida do processo) e usado
 * pelos 3 entry points de playback (`playFile`/`playUrl`/`playSmb`, ver
 * VRActivity.kt) e pelo hook `updateMediaProgress` (chamado pelo C++ via
 * JNI, ver `PlaybackProgressThrottle` para a frequencia real).
 */
class PlaybackHistoryTracker internal constructor(
    private val dao: PlaybackHistoryDao,
    private val scope: CoroutineScope,
    private val throttle: PlaybackProgressThrottle,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
) {
    constructor(context: Context) : this(
        dao = AppDatabase.getInstance(context).playbackHistoryDao(),
        scope = CoroutineScope(Dispatchers.IO + SupervisorJob()),
        throttle = PlaybackProgressThrottle(),
    )

    // Estado da midia tocando agora — atualizado a cada `startTracking` e a
    // cada save de progresso (para o proximo save "herdar" positionMs/
    // durationMs mais recentes sem precisar reconsultar o Room).
    @Volatile
    private var current: PlaybackHistory? = null

    /**
     * Chamado pelos 3 entry points de playback (T9.2/T9.3: "e aqui que voce
     * tem o path/titulo/fonte disponiveis para popular o registro"), ANTES
     * de `nativePlayVideo`/`nativePlaySmb`. Reseta o throttle (nova midia =
     * nova janela de 10s) e prepara o registro que sera de fato gravado na
     * primeira chamada de [onProgress].
     *
     * Nao grava no Room aqui de imediato — so quando o primeiro `onProgress`
     * chegar com `totalSec > 0` (temos duracao real). Gravar um registro com
     * `durationMs = 0` imediatamente poluiria a tela de T9.4 com uma entrada
     * sem progresso visivel enquanto o video ainda esta carregando.
     */
    fun startTracking(
        source: PlaybackSource,
        title: String,
    ) {
        throttle.reset()
        current =
            PlaybackHistory(
                historyKey = source.historyKey(),
                title = title,
                mediaPath = source.mediaPath(),
                positionMs = 0L,
                durationMs = 0L,
                lastPlayedAt = System.currentTimeMillis(),
                thumbnailPath = null,
                sourceType = source.historySourceType(),
                serverInfo = source.serverInfoJson(),
            )
    }

    /**
     * T9.2. Chamado a partir de `VRActivity.updateMediaProgress` (que por
     * sua vez e chamado pelo C++ via JNI, ~10x/segundo — ver
     * [PlaybackProgressThrottle]). So grava de fato quando o throttle libera
     * (~a cada 10s) e quando ha uma midia sendo rastreada
     * ([startTracking] ja foi chamado).
     */
    fun onProgress(
        currentSec: Float,
        totalSec: Float,
    ) {
        val base = current ?: return
        if (totalSec <= 0f) return
        if (!throttle.shouldSave()) return

        val updated =
            base.copy(
                positionMs = (currentSec * 1000).toLong().coerceAtLeast(0L),
                durationMs = (totalSec * 1000).toLong().coerceAtLeast(0L),
                lastPlayedAt = System.currentTimeMillis(),
            )
        current = updated
        scope.launch { dao.upsert(updated) }
    }

    /**
     * Força o salvamento imediato do progresso atual (sem esperar o throttle de 10s),
     * chamado ao encerrar a reprodução (ex: botão Fechar/X).
     */
    fun flushProgress(
        currentSec: Float,
        totalSec: Float,
    ) {
        val base = current ?: return
        if (totalSec <= 0f) return

        val updated =
            base.copy(
                positionMs = (currentSec * 1000).toLong().coerceAtLeast(0L),
                durationMs = (totalSec * 1000).toLong().coerceAtLeast(0L),
                lastPlayedAt = System.currentTimeMillis(),
            )
        current = updated
        scope.launch { dao.upsert(updated) }
    }

    /**
     * Encerra o rastreamento da mídia atual e reinicia o throttle.
     */
    fun stopTracking() {
        current = null
        throttle.reset()
    }

    /**
     * T9.3: consulta se ja existe historico para [source] (mesma chave
     * composta de [PlaybackSource.historyKey]). Chamar SEMPRE de uma
     * coroutine fora da main thread (Room bloqueia query em main thread por
     * padrao) — a propria funcao ja e `suspend` e faz `withContext(IO)`
     * internamente, entao o chamador so precisa estar dentro de QUALQUER
     * coroutine.
     */
    suspend fun findExisting(source: PlaybackSource): PlaybackHistory? = withContext(ioDispatcher) { dao.findByKey(source.historyKey()) }

    /**
     * Batch variant of [findExisting] keyed by [PlaybackSource.historyKey].
     * Chunked to stay under SQLite's 999 bound-variable limit on API 26.
     */
    suspend fun findExistingBatch(sources: List<PlaybackSource>): Map<String, PlaybackHistory> {
        if (sources.isEmpty()) return emptyMap()
        return findByKeysBatch(sources.map { it.historyKey() }.distinct())
    }

    /**
     * Batch lookup for a list of [MediaEntry] items, returning results keyed by [MediaEntry.path].
     */
    suspend fun findExistingForMediaEntries(
        entries: List<MediaEntry>,
        sourceFor: (MediaEntry) -> PlaybackSource,
    ): Map<String, PlaybackHistory> {
        if (entries.isEmpty()) return emptyMap()
        val pathAndKey = entries.map { it.path to sourceFor(it).historyKey() }
        val byKey = findByKeysBatch(pathAndKey.map { it.second }.distinct())
        if (byKey.isEmpty()) return emptyMap()
        return buildMap(pathAndKey.size) {
            for ((path, key) in pathAndKey) {
                byKey[key]?.let { put(path, it) }
            }
        }
    }

    private suspend fun findByKeysBatch(keys: List<String>): Map<String, PlaybackHistory> {
        if (keys.isEmpty()) return emptyMap()
        return withContext(ioDispatcher) {
            val result = HashMap<String, PlaybackHistory>(keys.size)
            keys.chunked(BATCH_QUERY_CHUNK_SIZE).forEach { chunk ->
                dao.findByKeys(chunk).forEach { entry ->
                    result[entry.historyKey] = entry
                }
            }
            result
        }
    }

    /** T9.4: lista completa, mais recentes primeiro. */
    suspend fun listRecent(): List<PlaybackHistory> = withContext(ioDispatcher) { dao.listRecentFirst() }

    suspend fun delete(historyKey: String) {
        withContext(ioDispatcher) { dao.deleteByKey(historyKey) }
    }
}

/**
 * T9.3: uma entrada de historico so vale a pena oferecer "retomar" se ainda
 * sobra progresso relevante — perto do fim (>= 97%) e tratado como "ja
 * terminou de assistir", entao comecar do zero de novo e o comportamento
 * certo sem perguntar nada. Constante extraida (em vez de inline) para
 * poder ser testada isoladamente (`PlaybackHistoryMappingTest`).
 */
fun PlaybackHistory.isResumable(): Boolean {
    if (durationMs <= 0L) return false
    if (positionMs < MIN_RESUMABLE_POSITION_MS) return false
    val fraction = positionMs.toDouble() / durationMs.toDouble()
    return fraction < RESUMABLE_MAX_FRACTION
}

private const val MIN_RESUMABLE_POSITION_MS = 5_000L
private const val RESUMABLE_MAX_FRACTION = 0.97
private const val BATCH_QUERY_CHUNK_SIZE = 500
