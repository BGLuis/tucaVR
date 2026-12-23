package com.tucavr

import android.net.Uri
import android.widget.Toast
import com.tucavr.chroma.PackedAlphaDetector
import com.tucavr.chroma.PassthroughMaskMode
import com.tucavr.debug.DebugTelemetryExporter
import com.tucavr.debug.VRLog
import com.tucavr.history.AppDatabase
import com.tucavr.history.historyKey
import com.tucavr.navigation.PlaybackSource
import com.tucavr.network.FtpCredentialStore
import com.tucavr.network.SftpCredentialStore
import com.tucavr.network.SmbCredentialStore
import com.tucavr.playlist.PlaylistItem
import com.tucavr.playlist.toPlaybackSource
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

/** Starts, tracks and stops the playback session of [VRActivity] for every source protocol. */
class PlaybackLauncher(private val activity: VRActivity) {
    // Fonte da reproducao atual (T-seek-ux) — setado nos 5 entry points de
    // playback abaixo. `PlaybackHistoryTracker.getCurrent()` ja guarda algo
    // parecido, mas ja convertido pro registro achatado do Room (perde
    // host/credenciais); isto aqui e o `PlaybackSource` original, usado
    // pra saber SE/COMO gerar a trilha de thumbnails de preview de arrasto
    // (so SMB/SFTP tem isso, ver NetworkThumbnailGenerator.getScrubStrip).
    var currentPlaybackSource: PlaybackSource? = null
        private set

    @Volatile
    var currentMediaMetadata: com.tucavr.filebrowser.MediaMetadata? = null
        private set

    var lastMediaProgressCurrent: Float = 0f
    var lastMediaProgressTotal: Float = 0f
    var lastKnownMediaIsLoading: Boolean = false
    var lastKnownMediaIsPlaying: Boolean = false

    @Volatile
    var currentAudioTrackOrdinal: Int = 0
        private set

    @Volatile
    var currentSessionId: String? = null
        private set

    @Volatile
    var sessionStartRealtimeMs: Long = 0L
        private set

    // F6: log de eventos por sessão — ver com.tucavr.debug.DebugEventLog.
    val debugEventLogWriter by lazy { com.tucavr.debug.DebugEventLogWriter(activity) }

    // Set while the playlist queue starts an item. With the browser or Full Stats up, Home and the
    // controls are hidden, so the queue only gets there by advancing on its own (#298).
    var queueDrivenStart = false
        private set

    private fun updateCurrentPlaybackSource(source: PlaybackSource?) {
        currentPlaybackSource = source
        currentMediaMetadata = null
        currentAudioTrackOrdinal = 0
        lastKnownMediaIsLoading = false
        lastKnownMediaIsPlaying = source != null
        if (source != null) {
            CoroutineScope(Dispatchers.IO).launch {
                currentMediaMetadata = com.tucavr.filebrowser.MediaMetadataReader.readCached(activity, source)
            }
        }
        activity.runOnUiThread {
            activity.presentation?.updateMediaState(false, source != null)
        }
    }

    private fun startSession(source: PlaybackSource) {
        val sessionId = java.util.UUID.randomUUID().toString().replace("-", "").take(8)
        currentSessionId = sessionId
        sessionStartRealtimeMs = android.os.SystemClock.elapsedRealtime()
        VRLog.activeSessionId = sessionId
        val (sourceType, sourceRedacted) = com.tucavr.debug.DebugTelemetryExporter.extractSourceInfo(source)
        VRLog.i("Starting playback session $sessionId for $sourceType $sourceRedacted")
        activity.nativeSetSessionId(sessionId)
        activity.ambientAudioManager.setDucked(true)
        // The browser and Full Stats would otherwise stay up over the video. A playlist advancing
        // on its own leaves them alone: the user is reading the page or watching the stats (#298).
        if (!queueDrivenStart && !activity.browserSession.browserDrivenStart) {
            activity.browserSession.returnToBrowserOnPlaybackExit = false
            activity.closeBrowserSession()
            activity.runOnUiThread { activity.modals.dismissFullStats() }
        } else if (activity.browserSession.browserDrivenStart) {
            activity.runOnUiThread { activity.modals.dismissFullStats() }
        }
        // T7.6: informa o idioma ativo para a auto-selecao de faixa de
        // legenda embutida (aplicada no proximo load nativo, se o usuario nao
        // tiver escolhido uma faixa manualmente).
        activity.nativeSetPreferredSubtitleLanguage(activity.languageStore.toSubtitleLanguageTag(activity.startupSystemLocale))
    }

    // T9.1-T9.3: os 3 entry points de playback (playFile/playUrl/playSmb) sao
    // exatamente onde path/titulo/fonte estao disponiveis para popular o
    // historico — chamam `historyTracker.startTracking` ANTES de iniciar a
    // reproducao nativa. `resumeAtMs` (T9.3, opcional, do prompt "Retomar de
    // XX:XX?" — ver VRPresentation.renderResumePrompt) vai direto como
    // posicao inicial pro load nativo (rust/core/src/playback.rs::load_at ja
    // faz seek + pre-roll durante a ABERTURA), em vez do antigo padrao de
    // carregar do zero e soh depois agendar um segundo nativeSeekVideo com
    // delay fixo — isso fazia DOIS carregamentos completos por resume (mais
    // lento) e, se o usuario trocasse de video antes do delay expirar, o
    // seek atrasado disparava contra a sessao NOVA (ja de outro video).

    private fun applyFormat3dOverride(source: PlaybackSource) {
        val cached = activity.format3dStore.get(source.historyKey())
        activity.nativeSetScreenModeOverride(cached ?: -1)
        val fov = activity.fisheyeFovStore.get(source.historyKey())
        activity.nativeSetFisheyeFov(fov)
        applyPassthroughMaskForSource(source)
    }

    private fun applyPassthroughMaskForSource(source: PlaybackSource) {
        val title = resolveSourceTitle(source)
        if (PackedAlphaDetector.isPackedAlpha(title)) {
            // Se o arquivo contiver convenção _alpha (DeoVR/HereSphere), ativa Packed Alpha (modo 2)
            activity.nativeSetChromaKeyMode(PassthroughMaskMode.PACKED_ALPHA.id)
            activity.nativeSetChromaKeySimilarity(FeatureFlags.getPackedAlphaOpacityMultiplier(activity))
            activity.nativeSetChromaKeySmoothness(FeatureFlags.getPackedAlphaCutoff(activity))
            activity.nativeSetChromaKeyColor(FeatureFlags.getPackedAlphaChoke(activity))
        } else {
            // Vídeo padrão sem convenção packed alpha no nome:
            // Só ativa máscara se o usuário tiver configurado Chroma Key (modo 1).
            // Packed Alpha (modo 2) NUNCA é ativado automaticamente para vídeos normais,
            // pois amostra as quinas/cunhas do vídeo e causaria artefatos visuais graves (cruz preta e distorção).
            val userMode = FeatureFlags.getPassthroughMaskMode(activity)
            val effectiveMode =
                if (userMode == PassthroughMaskMode.PACKED_ALPHA.id) {
                    PassthroughMaskMode.OFF.id
                } else {
                    userMode
                }
            activity.nativeSetChromaKeyMode(effectiveMode)
            if (effectiveMode == PassthroughMaskMode.CHROMA_KEY.id) {
                activity.nativeSetChromaKeyColor(FeatureFlags.getChromaKeyColor(activity))
                activity.nativeSetChromaKeySimilarity(FeatureFlags.getChromaKeySimilarity(activity))
                activity.nativeSetChromaKeySmoothness(FeatureFlags.getChromaKeySmoothness(activity))
            }
        }
    }

    fun isCurrentVideoPackedAlpha(): Boolean =
        currentPlaybackSource?.let { src ->
            PackedAlphaDetector.isPackedAlpha(resolveSourceTitle(src))
        } ?: false

    internal fun resolveSourceTitle(src: PlaybackSource): String =
        when (src) {
            is PlaybackSource.LocalFile -> File(src.path).name
            is PlaybackSource.Http -> src.url
            is PlaybackSource.Smb -> src.path.substringAfterLast("/")
            is PlaybackSource.Ftp -> src.path.substringAfterLast("/")
            is PlaybackSource.Sftp -> src.path.substringAfterLast("/")
            is PlaybackSource.Nfs -> src.path.substringAfterLast("/")
            is PlaybackSource.Dlna -> src.title
            is PlaybackSource.Webdav -> src.path.substringAfterLast("/")
        }

    fun playFile(
        filePath: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val resolvedSize = if (sizeBytes > 0L) sizeBytes else runCatching { File(filePath).length() }.getOrDefault(0L)
        val source = PlaybackSource.LocalFile(filePath, resolvedSize)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = File(filePath).name)
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlayVideo(filePath, (resumeAtMs ?: 0L) / 1000f)
        activity.requestUiPanelHidden()
    }

    // T7: URL HTTP(S) reusa o mesmo entry point que arquivo local — o
    // Demuxer (Rust) despacha por esquema (ver rust/core/src/demuxer.rs).
    fun playUrl(
        url: String,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Http(url)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = url)
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlayVideo(url, (resumeAtMs ?: 0L) / 1000f)
        activity.requestUiPanelHidden()
    }

    // T6.4: playback SMB tem entry point JNI dedicado porque as credenciais
    // vao como parametros separados, nunca uma URI unica com senha embutida
    // cruzando a fronteira JNI (ver nota em rust/bridge/src/network.rs).
    fun playSmb(
        server: com.tucavr.network.SmbServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Smb(server, path, sizeBytes)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlaySmb(
            server.host,
            server.port,
            server.share,
            path,
            server.username,
            server.password,
            server.domain,
            (resumeAtMs ?: 0L) / 1000f,
        )
        activity.requestUiPanelHidden()
    }

    // T6.4: mesma logica de playSmb acima, so que sem `share`/`domain` (FTP
    // nao tem esses conceitos).
    fun playFtp(
        server: com.tucavr.network.FtpServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Ftp(server, path, sizeBytes)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlayFtp(server.host, server.port, path, server.username, server.password, (resumeAtMs ?: 0L) / 1000f)
        activity.requestUiPanelHidden()
    }

    // T6.4: mesma logica acima, com `privateKey` (conteudo PEM, ver
    // `com.tucavr.network.SftpServer`) no lugar de `share`/`domain`.
    fun playSftp(
        server: com.tucavr.network.SftpServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Sftp(server, path, sizeBytes)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlaySftp(
            server.host,
            server.port,
            path,
            server.username,
            server.password,
            server.privateKey ?: "",
            server.hostKeyFingerprint ?: "",
            (resumeAtMs ?: 0L) / 1000f,
        )
        activity.requestUiPanelHidden()
    }

    // T5.4: playback NFS
    fun playNfs(
        server: com.tucavr.network.SavedServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Nfs(server, path, sizeBytes)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlayNfs(server.host, server.port, server.path, path, 3, (resumeAtMs ?: 0L) / 1000f)
        activity.requestUiPanelHidden()
    }

    // T7.4: playback DLNA
    fun playDlna(
        server: com.tucavr.network.SavedServer,
        title: String,
        url: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Dlna(server, title, url, sizeBytes)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = title)
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        activity.nativePlayVideo(url, (resumeAtMs ?: 0L) / 1000f)
        activity.requestUiPanelHidden()
    }

    // T3.2/T3.4: playback WebDAV
    fun playWebdav(
        server: com.tucavr.network.SavedServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Webdav(server, path, sizeBytes)
        if (activity.consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        activity.historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)

        val password = com.tucavr.network.ServerCredentialStore.getInstance(activity).getPassword(server.id)
        var useHttps = false
        var acceptInvalidCerts = false
        if (!server.extraJson.isNullOrEmpty()) {
            try {
                val json = org.json.JSONObject(server.extraJson)
                useHttps = json.optBoolean("useHttps", false)
                acceptInvalidCerts = json.optBoolean("acceptInvalidCerts", false)
            } catch (e: Exception) {
                // Ignora erro de parse, usa defaults
            }
        }

        activity.nativePlayWebdav(
            server.host,
            server.port,
            server.path,
            path,
            server.username,
            password,
            useHttps,
            acceptInvalidCerts,
            (resumeAtMs ?: 0L) / 1000f,
        )
        activity.requestUiPanelHidden()
    }

    fun processVideoUri(uri: Uri) {
        try {
            val pfd = activity.contentResolver.openFileDescriptor(uri, "r")
            if (pfd != null) {
                val fd = pfd.detachFd()
                val fdPath = "/proc/self/fd/$fd"
                val source = PlaybackSource.LocalFile(fdPath, 0L)
                updateCurrentPlaybackSource(source)
                activity.controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
                applyFormat3dOverride(source)
                activity.nativePlayVideo(fdPath, 0f)
            }
        } catch (e: Exception) {
            e.printStackTrace()
        }
    }

    /**
     * Encerra a reprodução do vídeo atual: salva a posição no histórico,
     * para o pipeline nativo de áudio/decodificação/renderização, oculta
     * a barra de controles e reabre o painel Home (navegador de arquivos).
     */
    fun stopPlayback() {
        activity.runOnUiThread {
            activity.ambientAudioManager.setDucked(false)
            currentPlaybackSource?.let {
                activity.historyTracker.flushProgress(lastMediaProgressCurrent, lastMediaProgressTotal)
            }
            activity.historyTracker.stopTracking()
            updateCurrentPlaybackSource(null)
            currentSessionId = null
            sessionStartRealtimeMs = 0L
            VRLog.activeSessionId = null
            DebugTelemetryExporter.onSessionEnded()
            debugEventLogWriter.close()
            lastMediaProgressCurrent = 0f
            lastMediaProgressTotal = 0f
            activity.secondScreen.secondScreenPickPending = false
            activity.closeSecondScreen()
            // closeSecondScreen skips the refresh when only a pick was pending.
            activity.controlsPresentation?.updateSecondScreenButton()
            activity.nativeStopVideo()
            activity.controlsPresentation?.resetPlaybackState()
            val shouldReturnToBrowser = activity.browserSession.returnToBrowserOnPlaybackExit
            activity.browserSession.returnToBrowserOnPlaybackExit = false
            // Se a Activity estiver finalizando ou destruída, não tenta recarregar painéis
            if (!activity.isFinishing && !activity.isDestroyed) {
                if (shouldReturnToBrowser) {
                    activity.browserSession.resumeBrowserSession()
                } else {
                    activity.nativeRequestUiPanelVisible()
                    activity.presentation?.popPlayer()
                    activity.presentation?.loadFiles()
                    activity.presentation?.onPlaybackStopped()
                }
            }
        }
    }

    /**
     * Aplica uma nova trilha de áudio e atualiza a reprodução imediatamente caso ativa.
     */
    fun switchAudioTrack(ordinal: Int) {
        currentAudioTrackOrdinal = ordinal
        activity.nativeSetAudioTrack(ordinal)
        if (currentPlaybackSource != null && lastMediaProgressCurrent > 0f) {
            activity.nativeSeekVideo(lastMediaProgressCurrent)
        }
    }

    /**
     * Toca um item da playlist na sessão OpenXR / Rust.
     */
    fun playPlaylistItem(item: PlaylistItem) {
        CoroutineScope(Dispatchers.Main).launch {
            val smbStore = SmbCredentialStore.getInstance(activity)
            val ftpStore = FtpCredentialStore.getInstance(activity)
            val sftpStore = SftpCredentialStore.getInstance(activity)
            val savedServerDao = AppDatabase.getInstance(activity).savedServerDao()
            val source =
                withContext(Dispatchers.IO) {
                    item.toPlaybackSource(smbStore, ftpStore, sftpStore, savedServerDao)
                }
            if (source == null) {
                // Item indisponível (servidor offline / desconhecido). Pular para o próximo sem crashar.
                activity.runOnUiThread {
                    val text = activity.localizedContext().getString(R.string.playlists_item_unavailable, item.title)
                    Toast.makeText(activity, text, Toast.LENGTH_SHORT).show()
                    activity.playlistQueueManager.playNext()
                }
                return@launch
            }

            queueDrivenStart = true
            try {
                when (source) {
                    is PlaybackSource.LocalFile -> playFile(source.path, source.sizeBytes)
                    is PlaybackSource.Http -> playUrl(source.url)
                    is PlaybackSource.Smb -> playSmb(source.server, source.path, source.sizeBytes)
                    is PlaybackSource.Nfs -> playNfs(source.server, source.path, source.sizeBytes)
                    is PlaybackSource.Dlna -> playDlna(source.server, source.title, source.url, source.sizeBytes)
                    is PlaybackSource.Ftp -> playFtp(source.server, source.path, source.sizeBytes)
                    is PlaybackSource.Sftp -> playSftp(source.server, source.path, source.sizeBytes)
                    is PlaybackSource.Webdav -> playWebdav(source.server, source.path, source.sizeBytes)
                }
            } finally {
                queueDrivenStart = false
            }
        }
    }
}
