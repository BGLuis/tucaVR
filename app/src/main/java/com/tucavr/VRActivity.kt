package com.tucavr

import android.app.ActivityManager
import android.app.NativeActivity
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Bitmap
import android.hardware.display.DisplayManager
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.SystemClock
import android.provider.OpenableColumns
import android.provider.Settings
import android.text.Editable
import android.text.TextWatcher
import android.view.InputDevice
import android.view.MotionEvent
import android.view.Surface
import android.view.ViewGroup
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.Toast
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import com.tucavr.browser.engine.VRBrowserController
import com.tucavr.browser.presentation.VRWebBrowserPresentation
import com.tucavr.chroma.PackedAlphaDetector
import com.tucavr.chroma.PassthroughMaskMode
import com.tucavr.codec.CodecCapabilityManager
import com.tucavr.debug.DebugTelemetryExporter
import com.tucavr.debug.VRLog
import com.tucavr.designsystem.KeyboardBinding
import com.tucavr.environment.CustomEnvironmentInstaller
import com.tucavr.environment.InstallResult
import com.tucavr.filebrowser.NetworkThumbnailGenerator
import com.tucavr.filebrowser.ThumbnailCache
import com.tucavr.history.AppDatabase
import com.tucavr.history.PlaybackHistoryTracker
import com.tucavr.history.historyKey
import com.tucavr.navigation.PlaybackSource
import com.tucavr.network.FisheyeFovPreferenceStore
import com.tucavr.network.Format3DPreferenceStore
import com.tucavr.network.FtpCredentialStore
import com.tucavr.network.LegacyCredentialMigrator
import com.tucavr.network.NetworkPreferenceStore
import com.tucavr.network.ServerCredentialStore
import com.tucavr.network.SftpCredentialStore
import com.tucavr.network.SmbCredentialStore
import com.tucavr.playlist.Playlist
import com.tucavr.playlist.PlaylistItem
import com.tucavr.playlist.PlaylistQueueManager
import com.tucavr.playlist.toPlaybackSource
import com.tucavr.subtitles.SubtitleCanvasRasterizer
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.io.IOException

class VRActivity : NativeActivity() {
    private var virtualDisplay: android.hardware.display.VirtualDisplay? = null
    private var presentation: VRPresentation? = null
    private var xrSessionFocused = false

    private var controlsVirtualDisplay: android.hardware.display.VirtualDisplay? = null
    private var controlsPresentation: VRControlsPresentation? = null

    private var modalVirtualDisplay: android.hardware.display.VirtualDisplay? = null
    var modalPresentation: VRModalPresentation? = null

    private var browserVirtualDisplay: android.hardware.display.VirtualDisplay? = null
    var browserPresentation: VRWebBrowserPresentation? = null
    var browserController: VRBrowserController? = null

    // ==================== TECLADO NATIVO (ver VRPresentation.buildVoidEditText) ====================
    // `nativeKeyboardProxy` e um EditText REAL, anexado direto na janela
    // desta Activity (`addContentView`, nao numa VirtualDisplay) — e o unico
    // jeito de um EditText deste app receber o IME de verdade (ver
    // raciocinio completo em VRPresentation.kt, secao "TECLADO NATIVO").
    // Apps `com.oculus.vr.mode=vr_only` (ver AndroidManifest.xml) nao
    // compositam Views 2D extras da Activity no headset — so a superficie
    // OpenXR e mostrada — entao este proxy nunca aparece visualmente pro
    // usuario; ele so precisa EXISTIR com foco real de janela pra o Horizon
    // OS (com `oculus.software.overlay_keyboard` declarado no manifest)
    // mostrar o teclado do sistema como overlay 3D. NUNCA validado em
    // headset real (sem hardware disponivel nesta sessao) — o mecanismo em
    // si e o mesmo da amostra oficial
    // sdk/meta-openxr-sdk/Samples/XrSamples/XrOverlayKeyboard/java/.../MainActivity.java
    // (inclusive o delay de 300ms antes de focar, "pra garantir que a view
    // ja esta anexada a janela" — copiado de la, nao um numero arbitrario).
    private lateinit var nativeKeyboardProxy: EditText
    private var keyboardMirrorWatcher: TextWatcher? = null
    private var keyboardMirrorTarget: KeyboardBinding? = null
    private var pendingHideRunnable: Runnable? = null

    // Hook de teste (soak test via adb, ver scripts/soak-test.sh): permite disparar
    // playback sem controller, ex. `adb shell am start -n com.tucavr/.VRActivity
    // -e video_path /sdcard/Movies/test.mp4`. Sem isso o soak test só mediria app
    // ocioso, não reprodução de vídeo de fato (o cenário que a DoD pede medir).
    // Atrasado pós-onResume porque a sessão OpenXR nativa (render loop em C++) é
    // inicializada de forma assíncrona pelo NativeActivity — chamar nativePlayVideo
    // cedo demais arrisca chamar antes da textura/surface estarem prontas.
    private var pendingAutoPlayPath: String? = null
    private var pendingAutoPlayScreenMode: Int = -1
    private var autoPlayDispatched = false
    private val autoPlayHandler = android.os.Handler(android.os.Looper.getMainLooper())

    // Poll do erro de load() que falhou (codec nao suportado, etc.) — ver nativeTakeLastPlaybackError.
    private val playbackErrorPoll =
        object : Runnable {
            override fun run() {
                nativeTakeLastPlaybackError()?.let { rawError ->
                    // The decoder failure goes first: when its reload fails, the message names
                    // the codec's MIME type, which the unsupported-codec check also matches.
                    val displayMsg =
                        if (rawError.startsWith(VIDEO_DECODER_FAILED_PREFIX)) {
                            localizedContext().getString(R.string.video_decoder_failed_error)
                        } else if (rawError.contains("video/av01", ignoreCase = true) ||
                            rawError.contains("video/x-vnd.on2.vp9", ignoreCase = true) ||
                            rawError.contains("não possui suporte de hardware", ignoreCase = true) ||
                            rawError.contains("nao possui suporte de hardware", ignoreCase = true)
                        ) {
                            localizedContext().getString(R.string.codec_hw_unsupported_error)
                        } else {
                            rawError
                        }
                    Toast.makeText(this@VRActivity, displayMsg, Toast.LENGTH_LONG).show()
                }
                autoPlayHandler.postDelayed(this, PLAYBACK_ERROR_POLL_MS)
            }
        }

    // T9.1-T9.3: unico dono do historico de reproducao neste processo (mesmo
    // ciclo de vida da Activity). `by lazy` porque so e usado depois que a
    // Activity ja existe (primeiro uso real e dentro de playFile/playUrl/
    // playSmb, chamados via VRPresentation apos onCreate).
    val historyTracker: PlaybackHistoryTracker by lazy { PlaybackHistoryTracker(this) }
    val playlistQueueManager: PlaylistQueueManager by lazy { PlaylistQueueManager() }
    val format3dStore: Format3DPreferenceStore by lazy { Format3DPreferenceStore(this) }
    val fisheyeFovStore: FisheyeFovPreferenceStore by lazy { FisheyeFovPreferenceStore(this) }
    val upscalingStore: UpscalingModeStore by lazy { UpscalingModeStore(this) }
    val thermalMonitor: ThermalMonitor by lazy { ThermalMonitor(this) }
    val screenTransformStore: ScreenTransformStore by lazy { ScreenTransformStore(this) }
    val screenPreferencesStore: ScreenPreferencesStore by lazy { ScreenPreferencesStore(this) }
    val environmentStore: EnvironmentStore by lazy { EnvironmentStore(this) }
    val lutStore: LutStore by lazy { LutStore(this) }
    val languageStore: LanguagePreferenceStore by lazy { LanguagePreferenceStore(this) }
    val networkPreferenceStore: NetworkPreferenceStore by lazy { NetworkPreferenceStore(this) }
    val browserSearchEngineStore: com.tucavr.browser.domain.BrowserSearchEngineStore by lazy {
        com.tucavr.browser.domain.BrowserSearchEngineStore(this)
    }

    fun applySavedScreenTransform(environmentId: String = environmentStore.getActiveEnvironment()) {
        val t = screenTransformStore.get(environmentId)
        if (t.isCustomized) {
            nativeSetScreenTransform(t.posX, t.posY, t.posZ, t.scaleX, t.scaleY)
        }
    }

    // Second video screen (#49): muted, flat, on the bridge's second player handle. Kotlin keeps only
    // whether it is open; native owns its transform and frames.
    var secondScreenOpen = false
        private set

    /**
     * Plays [path] (local file or http(s) URL) on the second screen, replacing its source when it is
     * already open. False when the second player could not start; the GLES fallback build has no
     * second screen at all.
     */
    fun openSecondScreen(path: String): Boolean {
        if (BuildConfig.GRAPHICS_API != "VULKAN" || !nativeOpenSecondScreen(path)) return false
        secondScreenOpen = true
        applySecondScreenTransform()
        controlsPresentation?.updateSecondScreenButton()
        return true
    }

    fun closeSecondScreen() {
        if (!secondScreenOpen) return
        nativeCloseSecondScreen()
        secondScreenOpen = false
        controlsPresentation?.updateSecondScreenButton()
    }

    // Set by the controls bar's second-screen button (#50): the next video the user picks in the file
    // browser opens on the second screen instead of replacing the main one.
    var secondScreenPickPending = false
        private set

    fun onSecondScreenButtonClicked() {
        when {
            secondScreenOpen -> closeSecondScreen()
            secondScreenPickPending -> secondScreenPickPending = false
            else -> {
                secondScreenPickPending = true
                showSecondScreenToast(R.string.player_second_screen_pick_hint)
                nativeRequestUiPanelVisible()
            }
        }
        controlsPresentation?.updateSecondScreenButton()
    }

    /**
     * Takes [source] for a pending second-screen pick. True means the caller must not play it on the main
     * screen. Playlist advances and in-app browser media always belong to the main screen.
     */
    fun consumeSecondScreenPick(source: PlaybackSource): Boolean {
        if (!secondScreenPickPending || queueDrivenStart || browserDrivenStart) return false
        secondScreenPickPending = false
        val path =
            when (source) {
                is PlaybackSource.LocalFile -> source.path
                is PlaybackSource.Http -> source.url
                is PlaybackSource.Dlna -> source.url
                // Network shares take their credentials through their own JNI entry points, which have no
                // second-player variant.
                else -> null
            }
        when {
            path == null -> showSecondScreenToast(R.string.player_second_screen_unsupported_source)
            !openSecondScreen(path) -> showSecondScreenToast(R.string.player_second_screen_failed)
        }
        requestUiPanelHidden()
        controlsPresentation?.updateSecondScreenButton()
        return true
    }

    fun showSecondScreenToast(messageRes: Int) {
        Toast.makeText(this, localizedContext().getString(messageRes), Toast.LENGTH_LONG).show()
    }

    // A width of 0 asks native for the default placement beside the main screen.
    private fun applySecondScreenTransform(environmentId: String = environmentStore.getActiveEnvironment()) {
        val t = screenTransformStore.getSecondScreen(environmentId)
        nativeSetSecondScreenTransform(t?.posX ?: 0f, t?.posY ?: 0f, t?.posZ ?: 0f, t?.scaleX ?: 0f)
    }

    // Último `quality_reason` visto em updateDebugHud (chamado ~10x/s pelo C++ via JNI) — usado
    // para disparar o Toast de sobrecarga não-térmica só na transição de entrada em
    // GpuOverload/FramePacingLag, não a cada poll (ver updateDebugHud/maybeWarnQualityOverload).
    var lastQualityReasonSeen: String = "NONE"

    private val thermalCallback: (ThermalMonitor.ThermalState) -> Unit = { state ->
        onThermalStateChanged(state)
    }

    private fun onThermalStateChanged(state: ThermalMonitor.ThermalState) {
        nativeSetThermalLevel(state.level.rawLevel)
        controlsPresentation?.onThermalStateChanged(state)

        if (state.actions.contains(ThermalMonitor.ThermalAction.SIMPLIFY_ENVIRONMENT) &&
            state.level >= ThermalMonitor.ThermalLevel.SEVERE
        ) {
            // Em estresse térmico SEVERE, força temporariamente modo OFF para resfriamento da GPU
            nativeSetUpscalingMode(UpscalingModeStore.Mode.OFF.id)
        } else if (state.level <= ThermalMonitor.ThermalLevel.MODERATE) {
            // Restaura o modo preferido quando a temperatura normaliza
            nativeSetUpscalingMode(upscalingStore.get().id)
        }

        // T4.5 / Seção 11: Degradação automática do áudio espacial por nível térmico.
        // MODERATE e acima → SimpleDownmix (modo 2) para reduzir carga de DSP.
        // NORMAL → restaura o modo persistido pelo usuário.
        if (state.level >= ThermalMonitor.ThermalLevel.MODERATE) {
            nativeSetSpatialAudioMode(2) // SimpleDownmix — baixo custo
        } else if (state.level == ThermalMonitor.ThermalLevel.NORMAL) {
            nativeSetSpatialAudioMode(FeatureFlags.getSpatialAudioMode(this))
        }

        if (state.actions.contains(ThermalMonitor.ThermalAction.PAUSE_PLAYBACK)) {
            // T14.1/T14.2: Em nível crítico/shutdown, pausa a reprodução imediatamente para resfriamento
            nativeTogglePlayPause()
            Toast.makeText(this, localizedContext().getString(R.string.thermal_critical_pause), Toast.LENGTH_LONG).show()
        } else if (state.actions.contains(ThermalMonitor.ThermalAction.WARN_USER) && state.level == ThermalMonitor.ThermalLevel.SEVERE) {
            Toast.makeText(this, localizedContext().getString(R.string.thermal_warning_reducing_quality), Toast.LENGTH_SHORT).show()
        }
    }

    /**
     * R-09 (PHASE-0.4-08-VERIFICACAO-PROFUNDA.md): avisa o usuário quando o `QualityController`
     * degrada por sobrecarga de GPU ou frame pacing — motivos não-térmicos que, ao contrário de
     * [onThermalStateChanged], não tinham nenhum feedback fora do HUD de debug. Dispara só na
     * transição de ENTRADA em cada motivo (não a cada chamada de `updateDebugHud`, ~10x/s),
     * comparando contra [lastQualityReasonSeen].
     */
    private fun maybeWarnQualityOverload(qualityReason: String) {
        if (qualityReason != lastQualityReasonSeen) {
            val messageRes =
                when (qualityReason) {
                    "GpuOverload" -> R.string.quality_warning_gpu_overload
                    "FramePacingLag" -> R.string.quality_warning_frame_pacing_lag
                    else -> null
                }
            if (messageRes != null) {
                Toast.makeText(this, localizedContext().getString(messageRes), Toast.LENGTH_SHORT).show()
            }
            lastQualityReasonSeen = qualityReason
        }
    }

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

    @Volatile
    var isDebugStatsEnabled: Boolean = false
        private set

    var lastMediaProgressCurrent: Float = 0f
        private set
    var lastMediaProgressTotal: Float = 0f
        private set
    var lastKnownMediaIsLoading: Boolean = false
        private set
    var lastKnownMediaIsPlaying: Boolean = false
        private set

    fun setDebugStatsEnabled(enabled: Boolean) {
        isDebugStatsEnabled = enabled
        refreshNativeDebugStatsStream()
        controlsPresentation?.onDebugStatsFlagChanged(enabled)
    }

    fun refreshNativeDebugStatsStream() {
        nativeSetDebugStatsEnabled(
            DebugTelemetryExporter.shouldStreamNativeStats(
                panelEnabled = isDebugStatsEnabled,
                exportEnabled = FeatureFlags.isEnabled(this, FeatureFlags.Flag.DEBUG_STATS_EXPORT),
            ),
        )
    }

    @Volatile
    var currentAudioTrackOrdinal: Int = 0

    private fun updateCurrentPlaybackSource(source: PlaybackSource?) {
        currentPlaybackSource = source
        currentMediaMetadata = null
        currentAudioTrackOrdinal = 0
        lastKnownMediaIsLoading = false
        lastKnownMediaIsPlaying = source != null
        if (source != null) {
            CoroutineScope(Dispatchers.IO).launch {
                currentMediaMetadata = com.tucavr.filebrowser.MediaMetadataReader.readCached(this@VRActivity, source)
            }
        }
        runOnUiThread {
            presentation?.updateMediaState(false, source != null)
        }
    }

    private val subtitleRasterizer =
        SubtitleCanvasRasterizer { seq, rgba, width, height ->
            nativeUpdateTextSubtitleBitmap(seq, rgba, width, height)
        }

    // #171: Notifica o motor nativo quando novos dispositivos de saída de áudio
    // (fones Bluetooth, etc.) são conectados no meio da reprodução.
    // Debounce de 500ms para evitar disparos repetidos quando o Android reporta
    // múltiplos perfis (ex.: A2DP e LE Audio) do mesmo dispositivo.
    private var lastAudioReopenRequestTimeMs = 0L

    private val audioDeviceCallback =
        object : AudioDeviceCallback() {
            override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
                super.onAudioDevicesAdded(addedDevices)
                if (addedDevices?.any { it.isSink } == true) {
                    val now = android.os.SystemClock.uptimeMillis()
                    if (now - lastAudioReopenRequestTimeMs >= 500L) {
                        lastAudioReopenRequestTimeMs = now
                        nativeRequestAudioReopen()
                    }
                }
            }
        }

    // Ferramenta de debug (ver docs/DEBUGGING.md): troca o ScreenMode de um
    // video JA tocando sem precisar reiniciar o app/relançar o intent, ex.
    // `adb shell am broadcast -a com.tucavr.debug.SET_SCREEN_MODE --ei screen_mode 6`
    // (6 = Sphere180, ver a ordem do enum ScreenMode em vr_player_app.cpp/
    // vr_player_app_vulkan.cpp). So registrado se o app estiver debuggable
    // (`FLAG_DEBUGGABLE` — verdadeiro pro build `debug` do Gradle por
    // padrao) — nunca ativo num APK de release.
    private var debugReceiver: BroadcastReceiver? = null

    // Fonte unica pra "isto e um build debug" — usado tanto pro receiver
    // acima quanto pro HUD de debug (ver updateDebugHud/VRControlsPresentation).
    val isDebuggable: Boolean by lazy {
        (applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0
    }

    private fun registerDebugReceiverIfDebuggable() {
        if (!isDebuggable) return

        val receiver =
            object : BroadcastReceiver() {
                override fun onReceive(
                    context: Context,
                    intent: Intent,
                ) {
                    when (intent.action) {
                        ACTION_DEBUG_SET_SCREEN_MODE -> {
                            val mode = intent.getIntExtra(EXTRA_SCREEN_MODE, -1)
                            if (mode >= 0) nativeSetScreenMode(mode)
                        }
                        ACTION_DEBUG_CYCLE_SCREEN_MODE -> nativeCycle3DMode()
                        ACTION_DEBUG_OPEN_SECOND_SCREEN -> {
                            val path = intent.getStringExtra(EXTRA_SECOND_SCREEN_PATH)
                            if (!path.isNullOrBlank()) {
                                VRLog.i("debug second screen open: ok=${openSecondScreen(path)}")
                            }
                        }
                        ACTION_DEBUG_CLOSE_SECOND_SCREEN -> closeSecondScreen()
                        // Not persisted: places the second screen for captures, like SET_CAMERA_OFFSET.
                        ACTION_DEBUG_MOVE_SECOND_SCREEN ->
                            if (BuildConfig.GRAPHICS_API == "VULKAN") {
                                nativeSetSecondScreenTransform(
                                    intent.getFloatExtra("x", 0f),
                                    intent.getFloatExtra("y", 0f),
                                    intent.getFloatExtra("z", 0f),
                                    intent.getFloatExtra("width", 0f),
                                )
                            }
                        ACTION_DEBUG_SET_THERMAL_STATUS -> {
                            val status = intent.getIntExtra(EXTRA_THERMAL_STATUS, -1)
                            if (status >= 0) thermalMonitor.simulateThermalStatus(status)
                        }
                        ACTION_DEBUG_SET_ENVIRONMENT -> {
                            val envId = intent.getStringExtra(EXTRA_ENVIRONMENT_ID)
                            if (!envId.isNullOrBlank()) {
                                setVirtualEnvironment(envId)
                            }
                        }
                        ACTION_DEBUG_CAPTURE_FRAME -> {
                            val path = intent.getStringExtra(EXTRA_CAPTURE_PATH) ?: "/sdcard/vr-frame-capture.ppm"
                            nativeRequestFrameCapture(path)
                        }
                        ACTION_DEBUG_SET_CAMERA_OFFSET -> {
                            val yaw = intent.getFloatExtra("yaw", 0.0f)
                            val pitch = intent.getFloatExtra("pitch", 0.0f)
                            val x = intent.getFloatExtra("x", 0.0f)
                            val y = intent.getFloatExtra("y", 0.0f)
                            val z = intent.getFloatExtra("z", 0.0f)
                            nativeSetDebugCameraOffset(yaw, pitch, x, y, z)
                        }
                        // Dispara playback SFTP direto via adb, sem navegar a UI nem
                        // colocar o headset na cabeca — mesmo espirito do EXTRA_AUTO_PLAY_PATH
                        // (ver DEBUGGING.md secao 2 / scripts/soak-test.sh), mas para uma fonte
                        // de rede em vez de arquivo local, ja que EXTRA_AUTO_PLAY_PATH so chama
                        // playFile() (PlaybackSource.LocalFile). Util pra reproduzir sozinho um
                        // cenario de stall de rede de forma automatizada/repetivel.
                        ACTION_DEBUG_PLAY_SFTP -> {
                            val host = intent.getStringExtra(EXTRA_SFTP_HOST)
                            val path = intent.getStringExtra(EXTRA_SFTP_PATH)
                            if (!host.isNullOrBlank() && !path.isNullOrBlank()) {
                                val port = intent.getIntExtra(EXTRA_SFTP_PORT, 22)
                                val fp =
                                    intent.getStringExtra("extra_sftp_fingerprint")
                                        ?: nativeSftpProbeHostKey(host, port).takeIf { !it.startsWith("ERROR:") }
                                val server =
                                    com.tucavr.network.SftpServer(
                                        id = "debug-broadcast",
                                        name = "debug-broadcast",
                                        host = host,
                                        port = port,
                                        username = intent.getStringExtra(EXTRA_SFTP_USER) ?: "",
                                        password = intent.getStringExtra(EXTRA_SFTP_PASSWORD) ?: "",
                                        privateKey = null,
                                        hostKeyFingerprint = fp,
                                    )
                                playSftp(server, path)
                            }
                        }
                        // Generates the scrub strip of the current network source, as a seekbar
                        // drag does, and logs how long it took: measures the strip from adb without
                        // anyone holding the seekbar in the headset.
                        ACTION_DEBUG_GENERATE_SCRUB_STRIP -> {
                            val source = currentPlaybackSource
                            CoroutineScope(Dispatchers.IO).launch {
                                val startedAt = SystemClock.elapsedRealtime()
                                val strip =
                                    source?.let { NetworkThumbnailGenerator.getScrubStrip(this@VRActivity, this@VRActivity, it) }
                                val elapsedMs = SystemClock.elapsedRealtime() - startedAt
                                VRLog.i("debug scrub strip: ok=${strip != null} ms=$elapsedMs")
                            }
                        }
                    }
                }
            }
        val filter =
            IntentFilter().apply {
                addAction(ACTION_DEBUG_SET_SCREEN_MODE)
                addAction(ACTION_DEBUG_CYCLE_SCREEN_MODE)
                addAction(ACTION_DEBUG_OPEN_SECOND_SCREEN)
                addAction(ACTION_DEBUG_CLOSE_SECOND_SCREEN)
                addAction(ACTION_DEBUG_MOVE_SECOND_SCREEN)
                addAction(ACTION_DEBUG_SET_THERMAL_STATUS)
                addAction(ACTION_DEBUG_SET_ENVIRONMENT)
                addAction(ACTION_DEBUG_CAPTURE_FRAME)
                addAction(ACTION_DEBUG_SET_CAMERA_OFFSET)
                addAction(ACTION_DEBUG_PLAY_SFTP)
                addAction(ACTION_DEBUG_GENERATE_SCRUB_STRIP)
            }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            registerReceiver(receiver, filter)
        }
        debugReceiver = receiver
    }

    /**
     * Carimba nome + icone + cor na `ActivityManager.TaskDescription` da task.
     *
     * Por que isso existe: o app roda como `vr_only` / [NativeActivity], sem
     * nenhuma janela 2D. As superficies do sistema que listam apps em execucao
     * (recents do Android, e por tabela os paineis do Horizon OS montados em
     * cima dela) leem o rotulo da *task*, nao o `android:label` do pacote —
     * e sem TaskDescription a task de um app sem janela 2D pode acabar
     * renderizada sem nome nenhum ao sair do app. Setar isso explicitamente
     * remove a dependencia de qualquer fallback implicito.
     *
     * O icone so pode ser passado como resource id a partir da API 28 e via
     * `Builder` a partir da 33; abaixo disso resta o construtor so-com-rotulo,
     * que ainda garante a parte que importa aqui (o nome).
     */
    private fun applyTaskDescription() {
        val label = localizedContext().getString(R.string.app_name)
        // setPrimaryColor exige cor 100% opaca — colorBackground e #121212 (alpha FF).
        val primaryColor = com.tucavr.designsystem.VoidTheme.colorBackground
        val description =
            when {
                Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU ->
                    ActivityManager.TaskDescription.Builder()
                        .setLabel(label)
                        .setIcon(R.mipmap.ic_launcher)
                        .setPrimaryColor(primaryColor)
                        .build()

                Build.VERSION.SDK_INT >= Build.VERSION_CODES.P ->
                    @Suppress("DEPRECATION")
                    ActivityManager.TaskDescription(label, R.mipmap.ic_launcher, primaryColor)

                else ->
                    @Suppress("DEPRECATION")
                    ActivityManager.TaskDescription(label)
            }
        setTaskDescription(description)
    }

    private var startupSystemLocale: java.util.Locale = java.util.Locale.getDefault()

    override fun attachBaseContext(newBase: Context) {
        val locales = newBase.resources.configuration.locales
        startupSystemLocale = if (!locales.isEmpty) locales[0] else java.util.Locale.getDefault()
        val store = LanguagePreferenceStore(newBase)
        java.util.Locale.setDefault(store.resolveLocale(startupSystemLocale))
        super.attachBaseContext(store.createLocalizedContext(newBase, systemLocale = startupSystemLocale))
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        val previousLocale = languageStore.resolveLocale(startupSystemLocale)
        if (!newConfig.locales.isEmpty) startupSystemLocale = newConfig.locales[0]
        applyLanguagePreference()
        // configChanges also routes density, orientation and uiMode changes here; only a new UI
        // language, which under AUTO follows the system locale, is worth rebuilding the panels for.
        if (languageStore.resolveLocale(startupSystemLocale) == previousLocale) return
        nativeSetPreferredSubtitleLanguage(languageStore.toSubtitleLanguageTag(startupSystemLocale))
        rebuildPresentations(
            destination = presentation?.currentDestination ?: com.tucavr.navigation.Destination.Home,
            settingsCategory = presentation?.currentSettingsCategory ?: com.tucavr.screens.SettingsScreen.Category.VIDEO,
        )
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        ThumbnailCache.onTrimMemory(level)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        com.tucavr.designsystem.VoidTheme.init(this)

        applyTaskDescription()

        (getSystemService(Context.AUDIO_SERVICE) as? AudioManager)
            ?.registerAudioDeviceCallback(audioDeviceCallback, null)

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (!Environment.isExternalStorageManager()) {
                val intent = Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION)
                val uri = Uri.fromParts("package", packageName, null)
                intent.data = uri
                startActivity(intent)
            }
        } else {
            if (checkSelfPermission(android.Manifest.permission.READ_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(arrayOf(android.Manifest.permission.READ_EXTERNAL_STORAGE), 100)
            }
        }

        pendingAutoPlayPath = intent?.getStringExtra(EXTRA_AUTO_PLAY_PATH)
        pendingAutoPlayScreenMode = intent?.getIntExtra(EXTRA_SCREEN_MODE, -1) ?: -1

        // T11.1: Migra credenciais legadas para o Room / ServerCredentialStore se necessario
        CoroutineScope(Dispatchers.IO).launch {
            LegacyCredentialMigrator(
                this@VRActivity,
                AppDatabase.getInstance(this@VRActivity).savedServerDao(),
                ServerCredentialStore.getInstance(this@VRActivity),
            ).migrateIfNeeded()
        }

        playlistQueueManager.onPlayItemRequested = { item ->
            playPlaylistItem(item)
        }

        // Ver bloco de comentario acima de `nativeKeyboardProxy`.
        nativeKeyboardProxy = EditText(this)
        addContentView(
            nativeKeyboardProxy,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )

        // KEYBOARD_ACTIVE (ver rust/bridge/src/lib.rs): em vez de uma flag
        // manual setada "na mao" em showNativeKeyboardFor/hideNativeKeyboard
        // (primeira versao desta correcao — fragil, porque o teclado pode
        // fechar por um caminho que NAO passa por `hideNativeKeyboard`, ex.
        // o usuario aperta o botao de fechar do proprio teclado nativo, e a
        // flag ficaria presa em "ativo" pra sempre), usa a visibilidade REAL
        // do IME que o proprio Android/sistema reporta via
        // `WindowInsetsCompat.Type.ime()`. Isso e disparado toda vez que a
        // visibilidade do IME muda de verdade, seja por que caminho for —
        // fonte da verdade unica, nunca dessincroniza.
        ViewCompat.setOnApplyWindowInsetsListener(window.decorView) { _, insets ->
            nativeSetKeyboardActive(insets.isVisible(WindowInsetsCompat.Type.ime()))
            insets
        }

        registerDebugReceiverIfDebuggable()
        EnvironmentRegistry.loadFromAssets(assets)
        try {
            nativeSetCustomEnvironmentsDir(customEnvironmentInstaller.environmentsRoot.absolutePath)
        } catch (_: UnsatisfiedLinkError) {
            // The frozen GLES back-end does not implement custom environments.
        }
        CoroutineScope(Dispatchers.IO).launch { customEnvironmentInstaller.registerInstalled() }

        // "Buffer estilo YouTube" (ver media_logic::buffer_gate no lado
        // Rust): reporta a RAM total do aparelho uma vez no startup, pra o
        // teto do buffer profundo pausado escalar pelo dispositivo real em
        // vez de um número fixo cravado pro Quest 3 — um eventual aparelho
        // com menos RAM recebe um teto proporcionalmente menor, um com mais
        // RAM fica limitado pelo teto máximo do buffer_gate (mais RAM não
        // significa "guarde dezenas de segundos de vídeo", o compositor VR
        // também disputa essa memória).
        val memoryInfo = ActivityManager.MemoryInfo()
        (getSystemService(ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(memoryInfo)
        nativeSetDeviceTotalMemoryBytes(memoryInfo.totalMem)
        // MediaCodecList is read off the main thread; until the list arrives, the native side
        // creates decoders by MIME type.
        CoroutineScope(Dispatchers.IO).launch {
            nativeSetVideoDecoders(CodecCapabilityManager.nativeDecoderList())
        }

        // Set before the first XR frame so the environment never shows behind the intro; VRPresentation clears it.
        nativeSetIntroActive(!IntroSequenceController.hasCompletedIntroOnce)

        applyPersistedSettingsToNative()

        // F8: ANR e crash nativo (inclusive o abort do ART no teardown Vulkan)
        // não deixam rastro no handler de exceções da JVM abaixo — ApplicationExitInfo
        // é a única fonte pra essas duas classes de morte do processo. Custo: uma leitura no arranque, zero em runtime.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            com.tucavr.debug.ApplicationExitInfoReporter.checkAndReport(this)
        }

        // N6: Captura de crashes não tratados para arquivo de diagnóstico com session ID
        val previousHandler = Thread.getDefaultUncaughtExceptionHandler()
        Thread.setDefaultUncaughtExceptionHandler { thread, throwable ->
            val sid = currentSessionId ?: "--------"
            VRLog.e("Crash nao capturado na thread ${thread.name} (sessao $sid)", throwable)
            try {
                val debugDir = getExternalFilesDir("debug")
                if (debugDir != null) {
                    if (!debugDir.exists()) debugDir.mkdirs()
                    val timeStr = java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.US).format(java.util.Date())
                    val crashFile = File(debugDir, "crash-$sid-$timeStr.txt")
                    java.io.PrintWriter(java.io.FileWriter(crashFile)).use { writer ->
                        writer.println("Session ID: $sid")
                        writer.println("Timestamp: ${System.currentTimeMillis()}")
                        writer.println("Thread: ${thread.name} (ID: ${thread.id})")
                        // D-03: NUNCA interpolar currentPlaybackSource diretamente — o
                        // toString() sintetizado da data class de servidor (Smb/Ftp/Sftp/etc.)
                        // inclui o campo `password` em claro, e este arquivo sai do device via scripts/collect-debug.sh.
                        val (sourceType, sourceRedacted) =
                            com.tucavr.debug.DebugTelemetryExporter
                                .extractSourceInfo(currentPlaybackSource)
                        writer.println("Current Source: $sourceType $sourceRedacted")
                        writer.println("StackTrace:")
                        throwable.printStackTrace(writer)
                    }
                }
            } catch (_: Exception) {
            }
            previousHandler?.uncaughtException(thread, throwable)
        }

        // Handled in applyPersistedSettingsToNative()
    }

    private fun applyPersistedSettingsToNative() {
        nativeSetFoveationMode(FeatureFlags.getFoveatedRenderingMode(this))
        nativeSetPauseOnExit(FeatureFlags.isEnabled(this, FeatureFlags.Flag.PAUSE_ON_EXIT))
        nativeSetAmbientMode(FeatureFlags.isEnabled(this, FeatureFlags.Flag.AMBIENT_MODE))

        nativeSetEnvironmentBrightness(FeatureFlags.getEnvironmentBrightness(this))
        nativeSetScreenGlowIntensity(FeatureFlags.getScreenGlowIntensityFloat(this))
        nativeSetColorTemperature(FeatureFlags.getColorTemperature(this))
        nativeSetHdrLuminance(HdrLuminanceStore(this).get())
        nativeSetNightMode(FeatureFlags.isNightModeEnabled(this))

        nativeSetPassthroughEnabled(FeatureFlags.isEnabled(this, FeatureFlags.Flag.PASSTHROUGH))
        nativeSetPassthroughStyle(
            FeatureFlags.getPassthroughOpacity(this),
            FeatureFlags.getPassthroughEdgeRendering(this),
        )
        val initialMaskMode = FeatureFlags.getPassthroughMaskMode(this)
        val safeInitialMode =
            if (initialMaskMode == PassthroughMaskMode.PACKED_ALPHA.id) {
                PassthroughMaskMode.OFF.id
            } else {
                initialMaskMode
            }
        nativeSetChromaKeyMode(safeInitialMode)
        if (safeInitialMode == PassthroughMaskMode.CHROMA_KEY.id) {
            nativeSetChromaKeyColor(FeatureFlags.getChromaKeyColor(this))
            nativeSetChromaKeySimilarity(FeatureFlags.getChromaKeySimilarity(this))
            nativeSetChromaKeySmoothness(FeatureFlags.getChromaKeySmoothness(this))
        }

        nativeSetSpatialAudioMode(FeatureFlags.getSpatialAudioMode(this))
        nativeSetSpatialAudioHeadTracking(FeatureFlags.isEnabled(this, FeatureFlags.Flag.SPATIAL_HEAD_TRACKING))
        nativeSetAudioScreenLocked(FeatureFlags.isEnabled(this, FeatureFlags.Flag.SPATIAL_SCREEN_LOCKED))

        nativeSetHandTrackingEnabled(FeatureFlags.isEnabled(this, FeatureFlags.Flag.HAND_TRACKING))
        nativeSetDominantHand(FeatureFlags.getDominantHandMode(this).id)

        isDebugStatsEnabled = FeatureFlags.isEnabled(this, FeatureFlags.Flag.DEBUG_STATS_PANEL)
        refreshNativeDebugStatsStream()

        val fovDeg = FeatureFlags.getUiPanelFov(this)
        val distanceM = FeatureFlags.getUiPanelDistance(this)
        nativeSetUiPanelGeometry(distanceM, fovDeg)
        nativeSetByButtonAsBack(FeatureFlags.isEnabled(this, FeatureFlags.Flag.BY_BUTTON_AS_BACK))
        nativeSetHoverHapticsEnabled(FeatureFlags.isEnabled(this, FeatureFlags.Flag.HOVER_HAPTICS))
        nativeSetDirectVideoLayerEnabled(FeatureFlags.isEnabled(this, FeatureFlags.Flag.DIRECT_VIDEO_LAYER))
        if (lutStore.hasActiveLut()) {
            lutStore.getActiveLutBytes()?.let { bytes ->
                nativeLoadVideoLut(bytes)
            }
        } else {
            nativeClearVideoLut()
        }

        nativeSetUpscalingMode(upscalingStore.get().id)
        nativeSetMatchContentFrameRate(FeatureFlags.isEnabled(this, FeatureFlags.Flag.MATCH_CONTENT_FRAME_RATE))
        nativeSetNetworkConnectTimeoutSecs(networkPreferenceStore.getConnectTimeoutSeconds())
        nativeSetPreferredSubtitleLanguage(languageStore.toSubtitleLanguageTag(startupSystemLocale))
        applyScreenPreferencesToNative()
    }

    private fun applyScreenPreferencesToNative() {
        val curvature = screenPreferencesStore.getCurvature()
        nativeSetScreenCurvature(curvature.value)
        // The browser panel is left flat: its toolbar always starts showing flat geometry, so curving it here
        // would make the first press of its geometry toggle do nothing.
        val aspect = screenPreferencesStore.getAspect()
        nativeSetScreenAspect(aspect.width, aspect.height)
        nativeSetBedMode(screenPreferencesStore.isBedMode())
    }

    // The Activity's own resources keep the language it was launched in, so its string lookups go
    // through this context, rebuilt after a language switch.
    @Volatile
    private var localizedContextCache: Context? = null

    private fun localizedContext(): Context =
        localizedContextCache
            ?: languageStore.createLocalizedContext(
                this,
                systemLocale = startupSystemLocale,
                forceOverride = true,
            ).also { localizedContextCache = it }

    private fun applyLanguagePreference() {
        localizedContextCache = null
        java.util.Locale.setDefault(languageStore.resolveLocale(startupSystemLocale))
    }

    /**
     * Switches the active UI and subtitle language live by rebuilding the VirtualDisplay Presentations
     * without recreating the NativeActivity / OpenXR session.
     */
    fun setAppLanguage(language: LanguagePreferenceStore.AppLanguage) {
        languageStore.set(language)
        applyLanguagePreference()
        nativeSetPreferredSubtitleLanguage(languageStore.toSubtitleLanguageTag(startupSystemLocale))
        runOnUiThread {
            rebuildPresentations(com.tucavr.navigation.Destination.Settings, com.tucavr.screens.SettingsScreen.Category.LANGUAGE)
        }
    }

    /**
     * Restores all configurable settings to factory defaults while keeping saved servers, credentials,
     * playback history, playlists, and downloads untouched.
     */
    fun restoreAllSettingsDefaults() {
        SettingsResetter.resetAll(this)
        applyLanguagePreference()
        modalStatsCoordinator.resetAll()
        nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
        nativeSetModalDocked(modalStatsCoordinator.isModalDocked, modalStatsCoordinator.dockedAzimuthDeg)
        nativeHideModalPanel()
        presentation?.hideFullDebugStats()
        ambientAudioManager.stopAmbient()
        nativeSetEnvironment(EnvironmentStore.DEFAULT_ENV)
        nativeResetScreenPosition()
        applyPersistedSettingsToNative()
        runOnUiThread {
            rebuildPresentations(com.tucavr.navigation.Destination.Settings, com.tucavr.screens.SettingsScreen.Category.ABOUT)
        }
    }

    private fun rebuildPresentations(
        destination: com.tucavr.navigation.Destination,
        settingsCategory: com.tucavr.screens.SettingsScreen.Category,
    ) {
        val controlsSnapshot = controlsPresentation?.snapshotUiState()

        virtualDisplay?.display?.let { display ->
            try {
                presentation?.dismiss()
            } catch (_: Exception) {
            }
            presentation =
                VRPresentation(
                    display = display,
                    activity = this,
                    initialDestination = destination,
                    initialSettingsCategory = settingsCategory,
                ).also { p ->
                    p.show()
                    if (xrSessionFocused) p.onXrSessionFocused()
                    if (currentPlaybackSource != null) {
                        p.updateMediaState(lastKnownMediaIsLoading, lastKnownMediaIsPlaying)
                    }
                    if (modalStatsCoordinator.isFullStatsActive) p.showFullDebugStats()
                }
        }

        controlsVirtualDisplay?.display?.let { display ->
            try {
                controlsPresentation?.dismiss()
            } catch (_: Exception) {
            }
            controlsPresentation =
                VRControlsPresentation(display, this) {
                    nativeTogglePlayPause()
                }.also { cp ->
                    cp.show()
                    cp.updatePassthroughState(FeatureFlags.isEnabled(this, FeatureFlags.Flag.PASSTHROUGH))
                    cp.onDebugStatsFlagChanged(isDebugStatsEnabled)
                    if (currentPlaybackSource != null && controlsSnapshot != null) {
                        cp.restoreUiState(controlsSnapshot)
                    }
                }
        }

        modalVirtualDisplay?.display?.let { display ->
            // Presentation.dismiss() does not hide the native modal quad, which would stay up empty
            // and swallow the next outside click. Compact stats keep the quad up instead: native
            // applies a pending show before a pending hide, so hiding and re-showing them below in
            // the same frame would leave the quad hidden.
            if (debugStatsMode != DebugStatsDisplayMode.COMPACT) modalPresentation?.dismissModal()
            try {
                modalPresentation?.dismiss()
            } catch (_: Exception) {
            }
            modalPresentation =
                VRModalPresentation(this, display).also { mp ->
                    mp.show()
                    if (debugStatsMode == DebugStatsDisplayMode.COMPACT) mp.showCompactDebugStats()
                }
        }

        browserPresentation?.refreshLocalization()
    }

    override fun onDestroy() {
        subtitleRasterizer.shutdown()
        (getSystemService(Context.AUDIO_SERVICE) as? AudioManager)
            ?.unregisterAudioDeviceCallback(audioDeviceCallback)

        // R-02: Para o vídeo e decodificadores/áudio nativos antes do teardown nativo
        stopPlayback()

        DebugTelemetryExporter.onSessionEnded()
        debugEventLogWriter.close()
        debugReceiver?.let { unregisterReceiver(it) }
        debugReceiver = null

        // R-01: Desmontagem ordenada e completa das Presentations e VirtualDisplays
        nativeSetBrowserActive(false)
        try {
            browserPresentation?.dismiss()
        } catch (_: Exception) {
        }
        browserPresentation = null
        browserVirtualDisplay?.release()
        browserVirtualDisplay = null
        browserController = null

        try {
            modalPresentation?.dismiss()
        } catch (_: Exception) {
        }
        modalPresentation = null
        modalVirtualDisplay?.release()
        modalVirtualDisplay = null

        try {
            controlsPresentation?.dismiss()
        } catch (_: Exception) {
        }
        controlsPresentation = null
        controlsVirtualDisplay?.release()
        controlsVirtualDisplay = null

        try {
            presentation?.dismiss()
        } catch (_: Exception) {
        }
        presentation = null
        virtualDisplay?.release()
        virtualDisplay = null

        super.onDestroy()
    }

    /**
     * Chamado por [VRPresentation] quando um [KeyboardBinding] (campo de texto do painel VR)
     * ganha foco. Foca o [nativeKeyboardProxy] para abrir o teclado nativo do Meta Quest,
     * pre-preenchido com o texto atual do [target], herda o `inputType` e `imeOptions`,
     * e liga um [TextWatcher] que espelha as alterações de volta para o [target].
     */
    fun showNativeKeyboardFor(target: KeyboardBinding) {
        // Cancela qualquer fechamento de teclado pendente (evita corrida ao alternar entre campos)
        pendingHideRunnable?.let {
            nativeKeyboardProxy.removeCallbacks(it)
            pendingHideRunnable = null
        }

        keyboardMirrorWatcher?.let { nativeKeyboardProxy.removeTextChangedListener(it) }

        keyboardMirrorTarget = target
        nativeKeyboardProxy.inputType = target.inputType
        nativeKeyboardProxy.imeOptions = target.imeOptions

        val currentText = target.currentText()
        nativeKeyboardProxy.setText(currentText)
        nativeKeyboardProxy.setSelection(nativeKeyboardProxy.text.length)

        nativeKeyboardProxy.setOnEditorActionListener { _, actionId, _ ->
            keyboardMirrorTarget?.onImeAction(actionId)
            true
        }

        val watcher =
            object : TextWatcher {
                override fun beforeTextChanged(
                    s: CharSequence?,
                    start: Int,
                    count: Int,
                    after: Int,
                ) {}

                override fun onTextChanged(
                    s: CharSequence?,
                    start: Int,
                    before: Int,
                    count: Int,
                ) {}

                override fun afterTextChanged(s: Editable) {
                    val current = keyboardMirrorTarget ?: return
                    val text = s.toString()
                    if (current.currentText().toString() != text) {
                        val sel = nativeKeyboardProxy.selectionStart.coerceIn(0, text.length)
                        current.onKeyboardText(text, sel)
                    }
                }
            }
        keyboardMirrorWatcher = watcher
        nativeKeyboardProxy.addTextChangedListener(watcher)

        // Delay de 300ms: mesmo valor usado pela amostra oficial (ver
        // comentario na declaracao de `nativeKeyboardProxy`) — sem ele, o
        // `requestFocus()` pode disparar antes da view estar de fato anexada
        // a janela (especialmente na primeira chamada, logo apos onCreate).
        nativeKeyboardProxy.postDelayed({
            nativeKeyboardProxy.requestFocus()
            val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
            val shown = imm.showSoftInput(nativeKeyboardProxy, InputMethodManager.SHOW_IMPLICIT)
            VRLog.d(
                "showNativeKeyboardFor: shown=$shown " +
                    "proxyDisplay=${nativeKeyboardProxy.display?.displayId} " +
                    "hasFocus=${nativeKeyboardProxy.hasFocus()}",
            )
        }, 300L)
    }

    /**
     * Sincroniza o texto do proxy da Activity quando o campo do painel sofre alteração
     * programática (ex.: colar, limpar, autocorreção).
     */
    fun syncKeyboardText(binding: KeyboardBinding) {
        if (keyboardMirrorTarget === binding) {
            val text = binding.currentText().toString()
            if (nativeKeyboardProxy.text.toString() != text) {
                keyboardMirrorWatcher?.let { nativeKeyboardProxy.removeTextChangedListener(it) }
                nativeKeyboardProxy.setText(text)
                nativeKeyboardProxy.setSelection(text.length)
                keyboardMirrorWatcher?.let { nativeKeyboardProxy.addTextChangedListener(it) }
            }
        }
    }

    /** Contraparte de [showNativeKeyboardFor] — chamado ao perder foco ou trocar de tela. */
    fun hideNativeKeyboard() {
        keyboardMirrorWatcher?.let { nativeKeyboardProxy.removeTextChangedListener(it) }
        keyboardMirrorWatcher = null
        keyboardMirrorTarget = null

        val runnable =
            object : Runnable {
                override fun run() {
                    nativeKeyboardProxy.clearFocus()
                    val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
                    imm.hideSoftInputFromWindow(nativeKeyboardProxy.windowToken, 0)
                    if (pendingHideRunnable === this) {
                        pendingHideRunnable = null
                    }
                }
            }
        pendingHideRunnable = runnable
        nativeKeyboardProxy.postDelayed(runnable, 300L)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        intent.getStringExtra(EXTRA_AUTO_PLAY_PATH)?.let {
            pendingAutoPlayPath = it
            pendingAutoPlayScreenMode = intent.getIntExtra(EXTRA_SCREEN_MODE, -1)
            autoPlayDispatched = false
        }
        intent.getStringExtra(EXTRA_CAPTURE_PATH)?.let { nativeRequestFrameCapture(it) }
        intent.getStringExtra(EXTRA_ENVIRONMENT_ID)?.let { setVirtualEnvironment(it) }
        if (intent.hasExtra("camera_yaw") || intent.hasExtra("camera_x") || intent.hasExtra("camera_z")) {
            val yaw = intent.getFloatExtra("camera_yaw", 0.0f)
            val pitch = intent.getFloatExtra("camera_pitch", 0.0f)
            val x = intent.getFloatExtra("camera_x", 0.0f)
            val y = intent.getFloatExtra("camera_y", 0.0f)
            val z = intent.getFloatExtra("camera_z", 0.0f)
            nativeSetDebugCameraOffset(yaw, pitch, x, y, z)
        }
    }

    override fun onResume() {
        super.onResume()
        val activeEnv = environmentStore.getActiveEnvironment()
        val isPassthrough =
            PassthroughSyncPolicy.isPassthroughActive(
                activeEnvironmentId = activeEnv,
                isFlagEnabled = FeatureFlags.isEnabled(this, FeatureFlags.Flag.PASSTHROUGH),
            )
        nativeSetEnvironment(PassthroughSyncPolicy.resolveEffectiveEnvironment(activeEnv))
        nativeSetPassthroughEnabled(isPassthrough)
        controlsPresentation?.updatePassthroughState(isPassthrough)
        applySavedScreenTransform(activeEnv)
        presentation?.loadFiles()
        thermalMonitor.startMonitoring(callback = thermalCallback)
        pendingAutoPlayPath?.let { path ->
            if (!autoPlayDispatched) {
                autoPlayDispatched = true
                val mode = pendingAutoPlayScreenMode
                autoPlayHandler.postDelayed({
                    playFile(path)
                    if (mode >= 0) nativeSetScreenMode(mode)
                }, AUTO_PLAY_DELAY_MS)
            }
        }
        autoPlayHandler.post(playbackErrorPoll)
    }

    override fun onPause() {
        super.onPause()
        thermalMonitor.stopMonitoring(thermalCallback)
        autoPlayHandler.removeCallbacks(playbackErrorPoll)
        // R-03: Garante o salvamento do progresso antes da Activity ir a segundo plano
        currentPlaybackSource?.let {
            historyTracker.flushProgress(lastMediaProgressCurrent, lastMediaProgressTotal)
        }
    }

    companion object {
        init {
            System.loadLibrary("vrplayer_native")
        }

        @JvmStatic
        fun onNativeScreenTransformChanged(
            activity: VRActivity,
            envId: String?,
            posX: Float,
            posY: Float,
            posZ: Float,
            scaleX: Float,
            scaleY: Float,
        ) {
            activity.runOnUiThread {
                val targetEnv = envId?.takeIf { it.isNotBlank() } ?: activity.environmentStore.getActiveEnvironment()
                activity.screenTransformStore.save(targetEnv, posX, posY, posZ, scaleX, scaleY)
            }
        }

        @JvmStatic
        fun onNativeScreenTransformReset(
            activity: VRActivity,
            envId: String?,
        ) {
            activity.runOnUiThread {
                val targetEnv = envId?.takeIf { it.isNotBlank() } ?: activity.environmentStore.getActiveEnvironment()
                activity.screenTransformStore.reset(targetEnv)
                // Native recenters the second screen beside the main one along with it.
                activity.screenTransformStore.resetSecondScreen(targetEnv)
            }
        }

        @JvmStatic
        fun onNativeSecondScreenTransformChanged(
            activity: VRActivity,
            envId: String?,
            posX: Float,
            posY: Float,
            posZ: Float,
            boundWidth: Float,
        ) {
            activity.runOnUiThread {
                val targetEnv = envId?.takeIf { it.isNotBlank() } ?: activity.environmentStore.getActiveEnvironment()
                activity.screenTransformStore.saveSecondScreen(targetEnv, posX, posY, posZ, boundWidth)
            }
        }

        @JvmStatic
        fun onNativeSecondScreenUnavailable(
            activity: VRActivity,
            reason: Int,
        ) {
            activity.runOnUiThread {
                if (!activity.secondScreenOpen) return@runOnUiThread
                activity.closeSecondScreen()
                activity.showSecondScreenToast(
                    if (reason == SECOND_SCREEN_LOAD_FAILED) {
                        R.string.player_second_screen_failed
                    } else {
                        R.string.player_second_screen_format_mismatch
                    },
                )
            }
        }

        // Reason values of onNativeSecondScreenUnavailable (SecondScreenUnavailableReason in native code).
        private const val SECOND_SCREEN_LOAD_FAILED = 1

        private const val PICK_VIDEO_REQUEST_CODE = 1001
        private const val PICK_ENVIRONMENT_REQUEST_CODE = 1002
        private const val PICK_LUT_REQUEST_CODE = 1003

        // Ver hook de auto-play em onCreate/onNewIntent/onResume.
        const val EXTRA_AUTO_PLAY_PATH = "video_path"
        const val EXTRA_SCREEN_MODE = "screen_mode"
        const val EXTRA_CAPTURE_PATH = "capture_path"

        // Ver registerDebugReceiverIfDebuggable — troca o ScreenMode ou simula status termico
        // de um video ja tocando via adb, sem relançar o intent/autoplay acima.
        const val ACTION_DEBUG_SET_SCREEN_MODE = "com.tucavr.debug.SET_SCREEN_MODE"
        const val ACTION_DEBUG_CYCLE_SCREEN_MODE = "com.tucavr.debug.CYCLE_SCREEN_MODE"

        // Second screen (#49) from adb, without the headset: open with a file path or URL, close, place.
        const val ACTION_DEBUG_OPEN_SECOND_SCREEN = "com.tucavr.debug.OPEN_SECOND_SCREEN"
        const val EXTRA_SECOND_SCREEN_PATH = "path"
        const val ACTION_DEBUG_CLOSE_SECOND_SCREEN = "com.tucavr.debug.CLOSE_SECOND_SCREEN"
        const val ACTION_DEBUG_MOVE_SECOND_SCREEN = "com.tucavr.debug.MOVE_SECOND_SCREEN"
        const val ACTION_DEBUG_SET_THERMAL_STATUS = "com.tucavr.debug.SET_THERMAL_STATUS"
        const val EXTRA_THERMAL_STATUS = "status"
        const val ACTION_DEBUG_SET_ENVIRONMENT = "com.tucavr.debug.SET_ENVIRONMENT"
        const val EXTRA_ENVIRONMENT_ID = "environment_id"
        const val ACTION_DEBUG_CAPTURE_FRAME = "com.tucavr.debug.CAPTURE_FRAME"
        const val ACTION_DEBUG_SET_CAMERA_OFFSET = "com.tucavr.debug.SET_CAMERA_OFFSET"

        // Ver ACTION_DEBUG_PLAY_SFTP em registerDebugReceiverIfDebuggable — playback SFTP
        // automatizado via adb, sem depender do headset estar sendo usado.
        const val ACTION_DEBUG_PLAY_SFTP = "com.tucavr.debug.PLAY_SFTP"
        const val EXTRA_SFTP_HOST = "host"
        const val EXTRA_SFTP_PORT = "port"
        const val EXTRA_SFTP_PATH = "path"
        const val EXTRA_SFTP_USER = "user"
        const val EXTRA_SFTP_PASSWORD = "password"
        const val ACTION_DEBUG_GENERATE_SCRUB_STRIP = "com.tucavr.debug.GENERATE_SCRUB_STRIP"
        private const val AUTO_PLAY_DELAY_MS = 3000L
        private const val PLAYBACK_ERROR_POLL_MS = 1000L

        // Prefix of the fatal video decoder error in rust/core/src/playback/video_thread.rs (#179);
        // the detail after it stays in logcat.
        private const val VIDEO_DECODER_FAILED_PREFIX = "Video decoder failed:"

        // Dimensões nominais dos VirtualDisplays de UI e Controles (devem bater com o nativo C++).
        const val UI_DISPLAY_WIDTH = 1920
        const val UI_DISPLAY_HEIGHT = 960
        const val CONTROLS_DISPLAY_WIDTH = 1582
        const val CONTROLS_DISPLAY_HEIGHT = 800
        const val MODAL_DISPLAY_WIDTH = 1024
        const val MODAL_DISPLAY_HEIGHT = 768
        const val BROWSER_DISPLAY_WIDTH = 2560
        const val BROWSER_DISPLAY_HEIGHT = 1440

        @JvmStatic
        fun openFilePicker(activity: VRActivity) {
            activity.runOnUiThread {
                val intent =
                    Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE)
                        type = "video/*"
                    }
                activity.startActivityForResult(intent, PICK_VIDEO_REQUEST_CODE)
            }
        }

        @JvmStatic
        fun openEnvironmentFilePicker(activity: VRActivity) {
            activity.runOnUiThread {
                val intent =
                    Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE)
                        type = "*/*"
                        putExtra(Intent.EXTRA_MIME_TYPES, arrayOf("model/gltf-binary", "application/octet-stream"))
                    }
                activity.startActivityForResult(intent, PICK_ENVIRONMENT_REQUEST_CODE)
            }
        }

        @JvmStatic
        fun openLutFilePicker(activity: VRActivity) {
            activity.runOnUiThread {
                val intent =
                    Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE)
                        type = "*/*"
                    }
                activity.startActivityForResult(intent, PICK_LUT_REQUEST_CODE)
            }
        }

        @JvmStatic
        fun setupVirtualDisplay(
            activity: VRActivity,
            surface: Surface,
            width: Int,
            height: Int,
        ) {
            activity.runOnUiThread {
                val displayManager = activity.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
                activity.virtualDisplay =
                    displayManager.createVirtualDisplay(
                        "VR_UI_Display",
                        width, height, 160,
                        surface,
                        DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION,
                    )

                activity.virtualDisplay?.display?.let { display ->
                    activity.presentation = VRPresentation(display, activity)
                    activity.presentation?.show()
                    if (activity.xrSessionFocused) activity.presentation?.onXrSessionFocused()
                }
            }
        }

        @JvmStatic
        fun onXrSessionFocused(activity: VRActivity) {
            activity.runOnUiThread {
                activity.xrSessionFocused = true
                activity.presentation?.onXrSessionFocused()
            }
        }

        private var lastDownTime: Long = 0

        @JvmStatic
        fun dispatchVRTouch(
            activity: VRActivity,
            x: Float,
            y: Float,
            action: Int,
        ) {
            activity.runOnUiThread {
                val now = android.os.SystemClock.uptimeMillis()
                if (action == android.view.MotionEvent.ACTION_DOWN) {
                    lastDownTime = now
                }

                val downTime = if (lastDownTime == 0L) now else lastDownTime
                val scaledX = (x * UI_DISPLAY_WIDTH.toFloat()).coerceIn(0f, UI_DISPLAY_WIDTH.toFloat())
                val scaledY = (y * UI_DISPLAY_HEIGHT.toFloat()).coerceIn(0f, UI_DISPLAY_HEIGHT.toFloat())
                val event =
                    android.view.MotionEvent.obtain(
                        downTime,
                        now,
                        action,
                        scaledX,
                        scaledY,
                        0,
                    )

                event.source = android.view.InputDevice.SOURCE_TOUCHSCREEN

                if (action == android.view.MotionEvent.ACTION_HOVER_MOVE) {
                    activity.presentation?.dispatchGenericMotionEvent(event)
                } else {
                    activity.presentation?.dispatchTouchEvent(event)
                }

                event.recycle()

                if (action == android.view.MotionEvent.ACTION_UP) {
                    lastDownTime = 0L
                }
            }
        }

        @JvmStatic
        fun dispatchVRScroll(
            activity: VRActivity,
            x: Float,
            y: Float,
            scrollDeltaY: Float,
        ) {
            activity.runOnUiThread {
                activity.presentation?.dispatchScroll(x, y, scrollDeltaY)
            }
        }

        @JvmStatic
        fun setupControlsVirtualDisplay(
            activity: VRActivity,
            surface: Surface,
            width: Int,
            height: Int,
        ) {
            activity.runOnUiThread {
                val displayManager = activity.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
                activity.controlsVirtualDisplay =
                    displayManager.createVirtualDisplay(
                        "VR_Controls_Display",
                        width, height, 160,
                        surface,
                        DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION,
                    )

                activity.controlsVirtualDisplay?.display?.let { display ->
                    activity.controlsPresentation =
                        VRControlsPresentation(display, activity) {
                            activity.nativeTogglePlayPause()
                        }
                    activity.controlsPresentation?.show()
                }
            }
        }

        private var lastControlsDownTime: Long = 0

        @JvmStatic
        fun dispatchControlsVRTouch(
            activity: VRActivity,
            x: Float,
            y: Float,
            action: Int,
        ) {
            activity.runOnUiThread {
                val now = android.os.SystemClock.uptimeMillis()
                if (action == android.view.MotionEvent.ACTION_DOWN) {
                    lastControlsDownTime = now
                }

                val downTime = if (lastControlsDownTime == 0L) now else lastControlsDownTime
                val event =
                    android.view.MotionEvent.obtain(
                        downTime,
                        now,
                        action,
                        x * CONTROLS_DISPLAY_WIDTH.toFloat(),
                        y * CONTROLS_DISPLAY_HEIGHT.toFloat(),
                        0,
                    )

                event.source = android.view.InputDevice.SOURCE_TOUCHSCREEN

                if (action == android.view.MotionEvent.ACTION_HOVER_MOVE) {
                    activity.controlsPresentation?.dispatchGenericMotionEvent(event)
                } else {
                    activity.controlsPresentation?.dispatchTouchEvent(event)
                }

                event.recycle()

                if (action == android.view.MotionEvent.ACTION_UP) {
                    lastControlsDownTime = 0L
                }
            }
        }

        @JvmStatic
        fun setupModalVirtualDisplay(
            activity: VRActivity,
            surface: Surface,
            width: Int,
            height: Int,
        ) {
            activity.runOnUiThread {
                val displayManager = activity.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
                activity.modalVirtualDisplay =
                    displayManager.createVirtualDisplay(
                        "VR_Modal_Display",
                        width, height, 160,
                        surface,
                        DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION,
                    )

                activity.modalVirtualDisplay?.display?.let { display ->
                    activity.modalPresentation = VRModalPresentation(activity, display)
                    activity.modalPresentation?.show()
                }
            }
        }

        private var lastModalDownTime: Long = 0

        @JvmStatic
        fun dispatchModalVRTouch(
            activity: VRActivity,
            x: Float,
            y: Float,
            action: Int,
        ) {
            activity.runOnUiThread {
                val now = android.os.SystemClock.uptimeMillis()
                if (action == android.view.MotionEvent.ACTION_DOWN) {
                    lastModalDownTime = now
                }

                val downTime = if (lastModalDownTime == 0L) now else lastModalDownTime
                val event =
                    android.view.MotionEvent.obtain(
                        downTime,
                        now,
                        action,
                        x * MODAL_DISPLAY_WIDTH.toFloat(),
                        y * MODAL_DISPLAY_HEIGHT.toFloat(),
                        0,
                    )

                event.source = android.view.InputDevice.SOURCE_TOUCHSCREEN

                if (action == android.view.MotionEvent.ACTION_HOVER_MOVE) {
                    activity.modalPresentation?.dispatchGenericMotionEvent(event)
                } else {
                    activity.modalPresentation?.dispatchTouchEvent(event)
                }

                event.recycle()

                if (action == android.view.MotionEvent.ACTION_UP) {
                    lastModalDownTime = 0L
                }
            }
        }

        @JvmStatic
        fun dispatchModalVRScroll(
            activity: VRActivity,
            x: Float,
            y: Float,
            scrollDeltaY: Float,
        ) {
            activity.runOnUiThread {
                activity.modalPresentation?.dispatchScroll(x, y, scrollDeltaY)
            }
        }

        @JvmStatic
        fun setupBrowserVirtualDisplay(
            activity: VRActivity,
            surface: Surface,
            width: Int,
            height: Int,
        ) {
            activity.runOnUiThread {
                if (activity.isDestroyed || activity.isFinishing) return@runOnUiThread
                val displayManager = activity.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
                val dpi = VRBrowserController.DEFAULT_DPI
                activity.browserVirtualDisplay =
                    displayManager.createVirtualDisplay(
                        "VR_Browser_Display",
                        width, height, dpi,
                        surface,
                        DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION,
                    )

                activity.browserVirtualDisplay?.display?.let { display ->
                    // Isolate WebView onto the VirtualDisplay's own DisplayContext so Chromium
                    // never mutates VRActivity's displayId (which would break InputMethodManager
                    // for nativeKeyboardProxy on display 0 with b/117267690).
                    val browserContext = activity.createDisplayContext(display)
                    val controller = VRBrowserController(browserContext, width, height, dpi)
                    activity.browserController = controller
                    activity.browserPresentation =
                        VRWebBrowserPresentation(
                            context = activity,
                            display = display,
                            browserController = controller,
                        )
                    activity.browserPresentation?.show()
                }
            }
        }

        private var lastBrowserDownTime: Long = 0

        @JvmStatic
        fun dispatchBrowserTouch(
            activity: VRActivity,
            normX: Float,
            normY: Float,
            action: Int,
        ) {
            activity.runOnUiThread {
                val now = android.os.SystemClock.uptimeMillis()
                if (action == android.view.MotionEvent.ACTION_DOWN) {
                    lastBrowserDownTime = now
                }

                val downTime = if (lastBrowserDownTime == 0L) now else lastBrowserDownTime
                val event =
                    MotionEvent.obtain(
                        downTime,
                        now,
                        action,
                        normX * BROWSER_DISPLAY_WIDTH.toFloat(),
                        normY * BROWSER_DISPLAY_HEIGHT.toFloat(),
                        0,
                    )

                event.source = InputDevice.SOURCE_TOUCHSCREEN

                if (action == android.view.MotionEvent.ACTION_HOVER_MOVE) {
                    activity.browserPresentation?.dispatchGenericMotionEvent(event)
                } else {
                    activity.browserPresentation?.dispatchTouchEvent(event)
                }

                event.recycle()

                if (action == MotionEvent.ACTION_UP) {
                    lastBrowserDownTime = 0L
                }
            }
        }

        @JvmStatic
        fun dispatchBrowserScroll(
            activity: VRActivity,
            normX: Float,
            normY: Float,
            scrollDeltaY: Float,
        ) {
            activity.runOnUiThread {
                activity.browserPresentation?.dispatchScroll(normX, normY, scrollDeltaY)
            }
        }

        @JvmStatic
        fun dismissModalFromNative(activity: VRActivity) {
            activity.runOnUiThread {
                activity.onModalDismissedFromNative()
                activity.modalPresentation?.dismissModal()
            }
        }

        @JvmStatic
        fun dismissFullStatsFromNative(activity: VRActivity) {
            activity.runOnUiThread { activity.dismissFullStats() }
        }

        @JvmStatic
        fun handleBackFromNative(activity: VRActivity): Boolean {
            val latch = java.util.concurrent.CountDownLatch(1)
            var handled = false
            activity.runOnUiThread {
                try {
                    if (activity.controlsPresentation?.hasOpenPopup() == true) {
                        handled = activity.controlsPresentation?.dismissOpenPopup() ?: false
                    } else if (activity.modalPresentation?.hasActiveModal() == true) {
                        activity.onModalDismissedFromNative()
                        activity.modalPresentation?.dismissModal()
                        handled = true
                    } else {
                        handled = activity.presentation?.handleBack() ?: false
                    }
                } finally {
                    latch.countDown()
                }
            }
            try {
                latch.await(100, java.util.concurrent.TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
            return handled
        }

        @JvmStatic
        fun updateMediaProgress(
            activity: VRActivity,
            currentSec: Float,
            totalSec: Float,
        ) {
            activity.runOnUiThread {
                activity.lastMediaProgressCurrent = currentSec
                activity.lastMediaProgressTotal = totalSec
                activity.controlsPresentation?.updateProgress(currentSec, totalSec)
                activity.presentation?.updatePlaybackProgress(currentSec, totalSec)
                // T9.2: mesmo hook que ja existia para a UI de controles —
                // chamado pelo C++ via JNI ~10x/segundo (ver
                // native/src/vr_player_app.cpp, `frameCount % 6 == 0` a
                // 60fps). O throttle de ~10s vive dentro do proprio
                // PlaybackHistoryTracker (PlaybackProgressThrottle) — aqui
                // so repassamos toda chamada, sem decidir throttle nesta
                // camada. Rodar dentro do mesmo runOnUiThread (em vez de
                // direto na thread JNI) mantem a mutacao do estado interno
                // do tracker (throttle/`current`) single-threaded, evitando
                // uma corrida de dados sem precisar de sincronizacao extra.
                activity.historyTracker.onProgress(currentSec, totalSec)
                activity.playlistQueueManager.onPlaybackProgress(currentSec, totalSec)
            }
        }

        @JvmStatic
        fun requestSubtitleRasterize(
            activity: VRActivity,
            seq: Long,
            utf8Text: ByteArray,
            alignment: Int,
            playResY: Float,
            packedSpans: IntArray?,
        ) {
            val text = String(utf8Text, Charsets.UTF_8)
            activity.subtitleRasterizer.requestRasterize(seq, text, alignment, playResY, packedSpans)
        }

        /**
         * "Buffer estilo YouTube" (ver media_logic::buffer_gate no lado
         * Rust): segundos de video ja bufferizados a frente do ponteiro de
         * reproducao, chamado na mesma cadencia de updateMediaProgress
         * (~10x/s). Alimenta a barra cinza (secondaryProgress) do SeekBar em
         * VRControlsPresentation — mesmo indicador que o YouTube usa.
         */
        @JvmStatic
        fun updateBufferedProgress(
            activity: VRActivity,
            bufferedAheadSec: Float,
        ) {
            activity.runOnUiThread {
                activity.controlsPresentation?.updateBufferedProgress(bufferedAheadSec)
            }
        }

        /**
         * Feedback de loading/play-pause — mesmo padrao/cadencia de
         * updateMediaProgress (chamado ~10x/s pelo C++ via JNI), mas SEM o
         * gate de `total > 0`: precisa dar sinal ja no primeiro load, antes
         * de qualquer duracao ser conhecida (ver comentario no C++). Estado
         * real da sessao Rust, nao um espelho otimista de cliques no
         * Kotlin — reage tambem a play/pause disparado pelo botao do
         * controle VR (ver toggle_video_state em vr_player_app.cpp).
         */
        @JvmStatic
        fun updateMediaState(
            activity: VRActivity,
            isLoading: Boolean,
            isPlaying: Boolean,
        ) {
            activity.lastKnownMediaIsLoading = isLoading
            activity.lastKnownMediaIsPlaying = isPlaying
            activity.runOnUiThread {
                activity.controlsPresentation?.updateMediaState(isLoading, isPlaying)
                activity.presentation?.updateMediaState(isLoading, isPlaying)
            }
        }

        // Estatísticas de debug (ver docs/DEBUGGING.md)
        @JvmStatic
        fun updateDebugHud(
            activity: VRActivity,
            text: String,
        ) {
            val sid = activity.currentSessionId
            if (sid != null) {
                val elapsed =
                    if (activity.sessionStartRealtimeMs > 0L) {
                        (android.os.SystemClock.elapsedRealtime() - activity.sessionStartRealtimeMs) / 1000f
                    } else {
                        0f
                    }
                DebugTelemetryExporter.recordHudSample(
                    context = activity,
                    sessionId = sid,
                    hudText = text,
                    source = activity.currentPlaybackSource,
                    elapsedSeconds = elapsed,
                )
            }

            val parsedStats = com.tucavr.debug.DebugStatsParser.parse(text)
            if (parsedStats != null) {
                if (sid != null) {
                    activity.debugEventLogWriter.recordSample(sid, parsedStats, System.currentTimeMillis())
                }
                activity.runOnUiThread {
                    activity.controlsPresentation?.updateQualityBadge(parsedStats.qualityLevel, parsedStats.qualityReason)
                    activity.maybeWarnQualityOverload(parsedStats.qualityReason)
                }
            }

            if (!activity.isDebugStatsEnabled) return
            activity.runOnUiThread {
                activity.modalPresentation?.updateDebugStats(text)
                activity.presentation?.updateFullDebugStats(text)
                activity.statsTelemetryListeners.forEach { it(text) }
            }
        }
    }

    override fun onActivityResult(
        requestCode: Int,
        resultCode: Int,
        data: Intent?,
    ) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == PICK_VIDEO_REQUEST_CODE && resultCode == RESULT_OK) {
            data?.data?.let { uri ->
                processVideoUri(uri)
            }
        } else if (requestCode == PICK_ENVIRONMENT_REQUEST_CODE && resultCode == RESULT_OK) {
            data?.data?.let { uri -> importEnvironment(uri) }
        } else if (requestCode == PICK_LUT_REQUEST_CODE && resultCode == RESULT_OK) {
            data?.data?.let { uri -> loadLutFromUri(uri) }
        }
    }

    val customEnvironmentInstaller: CustomEnvironmentInstaller by lazy {
        CustomEnvironmentInstaller(
            environmentsRoot = File(filesDir, "environments"),
            dao = AppDatabase.getInstance(this).customEnvironmentDao(),
            validate = ::nativeValidateEnvironmentFile,
            transcodeTextures = ::nativeTranscodeEnvironmentTextures,
        )
    }

    private fun importEnvironment(uri: Uri) {
        CoroutineScope(Dispatchers.IO).launch {
            val result =
                try {
                    val name = displayNameOf(uri)?.substringBeforeLast('.') ?: ""
                    contentResolver.openInputStream(uri)?.let { customEnvironmentInstaller.install(name, it) }
                        ?: InstallResult.Failed
                } catch (e: IOException) {
                    InstallResult.Failed
                } catch (e: SecurityException) {
                    InstallResult.Failed
                }
            val messageRes =
                when (result) {
                    is InstallResult.Installed -> R.string.env_import_success
                    is InstallResult.Rejected -> resources.getIdentifier(result.messageKey, "string", packageName)
                    InstallResult.Failed -> R.string.env_import_failed
                }
            withContext(Dispatchers.Main) {
                val text = localizedContext().getString(messageRes.takeIf { it != 0 } ?: R.string.env_import_failed)
                Toast.makeText(this@VRActivity, text, Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun displayNameOf(uri: Uri): String? =
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
            if (cursor.moveToFirst()) cursor.getString(0) else null
        }

    @Volatile
    var currentSessionId: String? = null
        private set

    @Volatile
    private var sessionStartRealtimeMs: Long = 0L

    // F6: log de eventos por sessão — ver com.tucavr.debug.DebugEventLog.
    private val debugEventLogWriter by lazy { com.tucavr.debug.DebugEventLogWriter(this) }

    // Set while the playlist queue starts an item. With the browser or Full Stats up, Home and the
    // controls are hidden, so the queue only gets there by advancing on its own (#298).
    private var queueDrivenStart = false

    // Set while playback is launched from the in-app browser (#115) so startSession preserves the
    // suspended browser page and stopPlayback returns directly to it instead of Home.
    private var browserDrivenStart = false
    private var returnToBrowserOnPlaybackExit = false

    private fun startSession(source: PlaybackSource) {
        val sessionId = java.util.UUID.randomUUID().toString().replace("-", "").take(8)
        currentSessionId = sessionId
        sessionStartRealtimeMs = android.os.SystemClock.elapsedRealtime()
        VRLog.activeSessionId = sessionId
        val (sourceType, sourceRedacted) = com.tucavr.debug.DebugTelemetryExporter.extractSourceInfo(source)
        VRLog.i("Starting playback session $sessionId for $sourceType $sourceRedacted")
        nativeSetSessionId(sessionId)
        ambientAudioManager.setDucked(true)
        // The browser and Full Stats would otherwise stay up over the video. A playlist advancing
        // on its own leaves them alone: the user is reading the page or watching the stats (#298).
        if (!queueDrivenStart && !browserDrivenStart) {
            returnToBrowserOnPlaybackExit = false
            closeBrowserSession()
            runOnUiThread { dismissFullStats() }
        } else if (browserDrivenStart) {
            runOnUiThread { dismissFullStats() }
        }
        // T7.6: informa o idioma ativo para a auto-selecao de faixa de
        // legenda embutida (aplicada no proximo load nativo, se o usuario nao
        // tiver escolhido uma faixa manualmente).
        nativeSetPreferredSubtitleLanguage(languageStore.toSubtitleLanguageTag(startupSystemLocale))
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
        val cached = format3dStore.get(source.historyKey())
        nativeSetScreenModeOverride(cached ?: -1)
        val fov = fisheyeFovStore.get(source.historyKey())
        nativeSetFisheyeFov(fov)
        applyPassthroughMaskForSource(source)
    }

    private fun applyPassthroughMaskForSource(source: PlaybackSource) {
        val title = resolveSourceTitle(source)
        if (PackedAlphaDetector.isPackedAlpha(title)) {
            // Se o arquivo contiver convenção _alpha (DeoVR/HereSphere), ativa Packed Alpha (modo 2)
            nativeSetChromaKeyMode(PassthroughMaskMode.PACKED_ALPHA.id)
            nativeSetChromaKeySimilarity(FeatureFlags.getPackedAlphaOpacityMultiplier(this))
            nativeSetChromaKeySmoothness(FeatureFlags.getPackedAlphaCutoff(this))
            nativeSetChromaKeyColor(FeatureFlags.getPackedAlphaChoke(this))
        } else {
            // Vídeo padrão sem convenção packed alpha no nome:
            // Só ativa máscara se o usuário tiver configurado Chroma Key (modo 1).
            // Packed Alpha (modo 2) NUNCA é ativado automaticamente para vídeos normais,
            // pois amostra as quinas/cunhas do vídeo e causaria artefatos visuais graves (cruz preta e distorção).
            val userMode = FeatureFlags.getPassthroughMaskMode(this)
            val effectiveMode =
                if (userMode == PassthroughMaskMode.PACKED_ALPHA.id) {
                    PassthroughMaskMode.OFF.id
                } else {
                    userMode
                }
            nativeSetChromaKeyMode(effectiveMode)
            if (effectiveMode == PassthroughMaskMode.CHROMA_KEY.id) {
                nativeSetChromaKeyColor(FeatureFlags.getChromaKeyColor(this))
                nativeSetChromaKeySimilarity(FeatureFlags.getChromaKeySimilarity(this))
                nativeSetChromaKeySmoothness(FeatureFlags.getChromaKeySmoothness(this))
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
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = File(filePath).name)
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlayVideo(filePath, (resumeAtMs ?: 0L) / 1000f)
        requestUiPanelHidden()
    }

    // T7: URL HTTP(S) reusa o mesmo entry point que arquivo local — o
    // Demuxer (Rust) despacha por esquema (ver rust/core/src/demuxer.rs).
    fun playUrl(
        url: String,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Http(url)
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = url)
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlayVideo(url, (resumeAtMs ?: 0L) / 1000f)
        requestUiPanelHidden()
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
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlaySmb(
            server.host,
            server.port,
            server.share,
            path,
            server.username,
            server.password,
            server.domain,
            (resumeAtMs ?: 0L) / 1000f,
        )
        requestUiPanelHidden()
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
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlayFtp(server.host, server.port, path, server.username, server.password, (resumeAtMs ?: 0L) / 1000f)
        requestUiPanelHidden()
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
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlaySftp(
            server.host,
            server.port,
            path,
            server.username,
            server.password,
            server.privateKey ?: "",
            server.hostKeyFingerprint ?: "",
            (resumeAtMs ?: 0L) / 1000f,
        )
        requestUiPanelHidden()
    }

    // T5.4: playback NFS
    fun playNfs(
        server: com.tucavr.network.SavedServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Nfs(server, path, sizeBytes)
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlayNfs(server.host, server.port, server.path, path, 3, (resumeAtMs ?: 0L) / 1000f)
        requestUiPanelHidden()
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
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = title)
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)
        nativePlayVideo(url, (resumeAtMs ?: 0L) / 1000f)
        requestUiPanelHidden()
    }

    // T3.2/T3.4: playback WebDAV
    fun playWebdav(
        server: com.tucavr.network.SavedServer,
        path: String,
        sizeBytes: Long = 0L,
        resumeAtMs: Long? = null,
    ) {
        val source = PlaybackSource.Webdav(server, path, sizeBytes)
        if (consumeSecondScreenPick(source)) return
        updateCurrentPlaybackSource(source)
        startSession(source)
        historyTracker.startTracking(source, title = path.substringAfterLast('/'))
        controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
        applyFormat3dOverride(source)

        val password = com.tucavr.network.ServerCredentialStore.getInstance(this).getPassword(server.id)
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

        nativePlayWebdav(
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
        requestUiPanelHidden()
    }

    private fun processVideoUri(uri: Uri) {
        try {
            val pfd = contentResolver.openFileDescriptor(uri, "r")
            if (pfd != null) {
                val fd = pfd.detachFd()
                val fdPath = "/proc/self/fd/$fd"
                val source = PlaybackSource.LocalFile(fdPath, 0L)
                updateCurrentPlaybackSource(source)
                controlsPresentation?.updateTitle(currentPlaybackSource?.let { resolveSourceTitle(it) } ?: "Desconhecido")
                applyFormat3dOverride(source)
                nativePlayVideo(fdPath, 0f)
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
        runOnUiThread {
            ambientAudioManager.setDucked(false)
            currentPlaybackSource?.let {
                historyTracker.flushProgress(lastMediaProgressCurrent, lastMediaProgressTotal)
            }
            historyTracker.stopTracking()
            updateCurrentPlaybackSource(null)
            currentSessionId = null
            sessionStartRealtimeMs = 0L
            VRLog.activeSessionId = null
            DebugTelemetryExporter.onSessionEnded()
            debugEventLogWriter.close()
            lastMediaProgressCurrent = 0f
            lastMediaProgressTotal = 0f
            secondScreenPickPending = false
            closeSecondScreen()
            // closeSecondScreen skips the refresh when only a pick was pending.
            controlsPresentation?.updateSecondScreenButton()
            nativeStopVideo()
            controlsPresentation?.resetPlaybackState()
            val shouldReturnToBrowser = returnToBrowserOnPlaybackExit
            returnToBrowserOnPlaybackExit = false
            // Se a Activity estiver finalizando ou destruída, não tenta recarregar painéis
            if (!isFinishing && !isDestroyed) {
                if (shouldReturnToBrowser) {
                    resumeBrowserSession()
                } else {
                    nativeRequestUiPanelVisible()
                    presentation?.popPlayer()
                    presentation?.loadFiles()
                    presentation?.onPlaybackStopped()
                }
            }
        }
    }

    external fun nativePlayVideo(
        path: String,
        startTimeSec: Float,
    )

    external fun nativeStopVideo()

    external fun nativeOpenSecondScreen(path: String): Boolean

    external fun nativeCloseSecondScreen()

    external fun nativeSetSecondScreenTransform(
        posX: Float,
        posY: Float,
        posZ: Float,
        boundWidth: Float,
    )

    external fun nativeSetCustomEnvironmentsDir(dir: String)

    external fun nativeValidateEnvironmentFile(path: String): String

    external fun nativeTranscodeEnvironmentTextures(modelPath: String): Int

    external fun nativeTogglePlayPause()

    external fun nativeSeekVideo(positionSeconds: Float)

    external fun nativeSetVolume(volume: Float)

    external fun nativeSetSpeed(speed: Float)

    external fun nativeCycleAudioTrack()

    external fun nativeRequestAudioReopen()

    // T1.4/T1.5: modo de exibicao 3D (ver ScreenMode em
    // native/src/vr_player_app.cpp e a codificacao em rust/bridge/src/lib.rs)
    // e swap-eyes. Chamadas baratas (so um atomic no lado Rust, sem I/O) —
    // seguro chamar direto da UI thread, sem coroutine/Dispatchers.IO.
    external fun nativeCycle3DMode(): Int

    external fun nativeGet3DMode(): Int

    external fun nativeSetScreenMode(mode: Int)

    external fun nativeSetScreenModeOverride(mode: Int)

    external fun nativeToggleSwapEyes(): Int

    external fun nativeGetSwapEyes(): Boolean

    external fun nativeToggleMonoView(): Boolean

    external fun nativeGetMonoView(): Boolean

    external fun nativeSetFisheyeFov(fov: Int)

    external fun nativeRequestUiPanelVisible()

    external fun nativeRequestUiPanelHidden()

    fun requestUiPanelHidden() {
        nativeRequestUiPanelHidden()
    }

    external fun nativeRequestControlsPanelVisible()

    external fun nativeShowModalPanel()

    external fun nativeHideModalPanel()

    external fun nativeIsModalActive(): Boolean

    external fun nativeSetModalDocked(
        docked: Boolean,
        azimuthDeg: Float,
    )

    external fun nativeSetFullStatsActive(active: Boolean)

    external fun nativeSetUiPanelGeometry(
        radius: Float,
        centralAngleDeg: Float,
    )

    external fun nativeSetByButtonAsBack(enabled: Boolean)

    external fun nativeSetHoverHapticsEnabled(enabled: Boolean)

    external fun nativeSetDirectVideoLayerEnabled(enabled: Boolean)

    external fun nativeSetIntroActive(active: Boolean)

    external fun nativeRequestFrameCapture(path: String)

    external fun nativeSetDebugCameraOffset(
        yaw: Float,
        pitch: Float,
        x: Float,
        y: Float,
        z: Float,
    )

    external fun nativeTakeLastPlaybackError(): String?

    // Fase 0.3 Seção 8: Fotos 360° e Fotos 3D estéreo (T8.3, T8.4)
    external fun nativeLoadPhotoBitmap(
        bitmap: Bitmap,
        screenMode: Int,
    ): Boolean

    external fun nativeClearPhoto()

    external fun nativeSetPhotoZoom(zoom: Float)

    external fun nativeSetPhotoPan(
        panX: Float,
        panY: Float,
    )

    /**
     * Hands [bitmap] to native; false when native did not take it (always on the GLES backend, which shows no photos).
     */
    fun loadPhoto(
        bitmap: Bitmap,
        screenMode: Int,
    ): Boolean = nativeLoadPhotoBitmap(bitmap, screenMode)

    fun clearPhoto() {
        nativeClearPhoto()
    }

    fun setPhotoZoom(zoom: Float) {
        nativeSetPhotoZoom(zoom)
    }

    fun setPhotoPan(
        panX: Float,
        panY: Float,
    ) {
        nativeSetPhotoPan(panX, panY)
    }

    external fun nativeLoadVideoLut(data: ByteArray): Boolean

    external fun nativeClearVideoLut()

    var onLutChanged: (() -> Unit)? = null

    fun openLutFilePicker() = openLutFilePicker(this)

    fun clearLut() {
        nativeClearVideoLut()
        lutStore.clear()
        runOnUiThread { onLutChanged?.invoke() }
    }

    fun loadLutFromUri(uri: Uri) {
        CoroutineScope(Dispatchers.IO).launch {
            try {
                val bytes = contentResolver.openInputStream(uri)?.use { it.readBytes() }
                if (bytes == null || bytes.isEmpty()) {
                    return@launch
                }
                val success = nativeLoadVideoLut(bytes)
                if (success) {
                    val name = displayNameOf(uri) ?: "custom.cube"
                    lutStore.save(name, bytes)
                    withContext(Dispatchers.Main) {
                        onLutChanged?.invoke()
                    }
                } else {
                    VRLog.w("Failed to parse or load .cube LUT from $uri")
                }
            } catch (e: Exception) {
                VRLog.e("Error loading LUT: ${e.message}")
            }
        }
    }

    /**
     * Exibe o modal de configurações e estilo do Passthrough no 3º Quad dedicado frontal (VRModalPresentation).
     */
    fun openPassthroughSettingsModal() {
        runOnUiThread {
            prepareCenteredModal()
            modalPresentation?.showPassthroughSettingsModal()
        }
    }

    /**
     * Executa a auto-detecção da cor de fundo de chroma key para o vídeo em reprodução.
     * Extrai um frame leve via [android.media.MediaMetadataRetriever] de forma assíncrona e analisa
     * as bordas perimétricas com [com.tucavr.chroma.ChromaColorDetector].
     */
    fun detectCurrentVideoChromaKey(onResult: (com.tucavr.chroma.ChromaDetectionResult?) -> Unit) {
        val source = currentPlaybackSource
        if (source == null) {
            onResult(null)
            return
        }
        val currentSec = lastMediaProgressCurrent
        val timeUs = (currentSec * 1_000_000L).toLong().coerceAtLeast(0L)
        val currentScreenMode = nativeGet3DMode()

        CoroutineScope(Dispatchers.IO).launch {
            var result: com.tucavr.chroma.ChromaDetectionResult? = null
            val retriever = android.media.MediaMetadataRetriever()
            try {
                when (source) {
                    is PlaybackSource.LocalFile -> retriever.setDataSource(source.path)
                    is PlaybackSource.Http -> retriever.setDataSource(source.url, emptyMap())
                    is PlaybackSource.Dlna -> retriever.setDataSource(source.url, emptyMap())
                    else -> {
                        // Protocolos customizados de rede sem endpoint MediaMetadataRetriever nativo
                    }
                }
                val bitmap =
                    retriever.getScaledFrameAtTime(timeUs, android.media.MediaMetadataRetriever.OPTION_CLOSEST, 320, 180)
                        ?: retriever.getScaledFrameAtTime(timeUs, android.media.MediaMetadataRetriever.OPTION_CLOSEST_SYNC, 320, 180)
                        ?: retriever.frameAtTime

                if (bitmap != null) {
                    result = com.tucavr.chroma.ChromaColorDetector.detectFromBitmap(bitmap, currentScreenMode)
                }
            } catch (e: Exception) {
                VRLog.e("VRActivity: Erro na auto-deteccao de chroma", e)
            } finally {
                try {
                    retriever.release()
                } catch (_: Exception) {
                }
            }
            withContext(Dispatchers.Main) {
                onResult(result)
            }
        }
    }

    /**
     * Exibe o modal de seleção de Ambientes Virtuais 3D no 3º Quad dedicado frontal (VRModalPresentation).
     */
    fun openEnvironmentSelectorModal() {
        runOnUiThread {
            prepareCenteredModal()
            modalPresentation?.showEnvironmentSelectorModal()
        }
    }

    val ambientAudioManager: AmbientAudioManager by lazy { AmbientAudioManager(this) }

    fun setPassthroughEnabled(
        enabled: Boolean,
        updatePrefs: Boolean = true,
    ) {
        if (updatePrefs) {
            FeatureFlags.setEnabled(this, FeatureFlags.Flag.PASSTHROUGH, enabled)
        }
        nativeSetPassthroughEnabled(enabled)
        runOnUiThread {
            controlsPresentation?.updatePassthroughState(enabled)
        }
    }

    fun setVirtualEnvironment(environmentId: String) {
        environmentStore.setActiveEnvironment(environmentId)
        val requiresPassthrough = PassthroughSyncPolicy.shouldEnablePassthroughForEnvironment(environmentId)
        if (requiresPassthrough) {
            setPassthroughEnabled(true)
            nativeSetEnvironment(PassthroughSyncPolicy.resolveEffectiveEnvironment(environmentId))
            ambientAudioManager.stopAmbient()
        } else {
            if (nativeIsPassthroughSupported()) {
                setPassthroughEnabled(false)
            }
            nativeSetEnvironment(environmentId)

            // Aplica transform customizado se o usuário já tiver ajustado a tela para este ambiente.
            // Se nunca customizou, o C++ já aplica o default de config.ini em LoadEnvironmentMesh.
            val transform = screenTransformStore.get(environmentId)
            if (transform.isCustomized) {
                nativeSetScreenTransform(
                    transform.posX,
                    transform.posY,
                    transform.posZ,
                    transform.scaleX,
                    transform.scaleY,
                )
            }
            if (secondScreenOpen) applySecondScreenTransform(environmentId)

            val volume = EnvironmentRegistry.get(environmentId)?.ambientVolume ?: 0.0f
            if (volume > 0.0f) {
                ambientAudioManager.playAmbient(environmentId, volume)
            } else {
                ambientAudioManager.stopAmbient()
            }
        }
    }

    fun resetScreenPosition() {
        val currentEnv = environmentStore.getActiveEnvironment()
        screenTransformStore.reset(currentEnv)
        // Native places an open second screen beside the main one again.
        screenTransformStore.resetSecondScreen(currentEnv)
        nativeResetScreenPosition()
    }

    fun recenterAndResetScreen() {
        val currentEnv = environmentStore.getActiveEnvironment()
        screenTransformStore.reset(currentEnv)
        // Native places an open second screen beside the main one again.
        screenTransformStore.resetSecondScreen(currentEnv)
        nativeResetScreenPosition()
        nativeRecenter()
    }

    /**
     * Fecha o modal frontal flutuante (3º Quad).
     */
    fun dismissModalPanel() {
        runOnUiThread {
            nativeHideModalPanel()
            modalPresentation?.dismissModal()
        }
    }

    fun openBrowserSession() {
        runOnUiThread {
            returnToBrowserOnPlaybackExit = false
            browserPresentation?.navigateToHome()
            nativeSetBrowserActive(true)
        }
    }

    fun closeBrowserSession() {
        runOnUiThread {
            returnToBrowserOnPlaybackExit = false
            nativeSetBrowserActive(false)
            browserPresentation?.navigateToHome()
            if (currentPlaybackSource == null && !isFinishing && !isDestroyed) {
                nativeRequestUiPanelVisible()
            }
        }
    }

    private fun suspendBrowserForPlayback() {
        nativeSetBrowserActive(false)
        browserPresentation?.suspendForPlayback()
    }

    private fun resumeBrowserSession() {
        browserPresentation?.resumeFromPlayback()
        nativeSetBrowserActive(true)
    }

    fun setBrowserGeometryMode(isCurved: Boolean) {
        nativeSetBrowserGeometryMode(isCurved)
    }

    fun canOpenInMetaBrowser(): Boolean = com.tucavr.browser.engine.MetaBrowserLauncher.isMetaBrowserInstalled(this)

    fun openUrlInMetaBrowser(url: String): Boolean = com.tucavr.browser.engine.MetaBrowserLauncher.openInMetaBrowser(this, url)

    fun playBrowserMedia(url: String) {
        runOnUiThread {
            returnToBrowserOnPlaybackExit = true
            suspendBrowserForPlayback()
            browserDrivenStart = true
            try {
                playUrl(url)
            } finally {
                browserDrivenStart = false
            }
        }
    }

    val modalStatsCoordinator = ModalStatsCoordinator()

    val debugStatsMode: DebugStatsDisplayMode
        get() = modalStatsCoordinator.debugStatsMode

    val statsTelemetryListeners = mutableListOf<(String) -> Unit>()

    private fun prepareCenteredModal() {
        modalStatsCoordinator.prepareForCenteredModal()
        nativeSetModalDocked(
            modalStatsCoordinator.isModalDocked,
            modalStatsCoordinator.dockedAzimuthDeg,
        )
        nativeShowModalPanel()
    }

    /**
     * Alterna o modo de exibição de estatísticas técnicas no ciclo de 3 estados (#99):
     * CLOSED -> COMPACT -> FULL -> CLOSED.
     */
    fun cycleDebugStatsMode() {
        runOnUiThread {
            when (modalStatsCoordinator.cycleMode()) {
                DebugStatsDisplayMode.COMPACT -> {
                    nativeSetModalDocked(
                        modalStatsCoordinator.isModalDocked,
                        modalStatsCoordinator.dockedAzimuthDeg,
                    )
                    nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
                    nativeShowModalPanel()
                    modalPresentation?.showCompactDebugStats()
                    presentation?.hideFullDebugStats()
                }
                DebugStatsDisplayMode.FULL -> {
                    modalPresentation?.dismissModal()
                    nativeSetModalDocked(
                        modalStatsCoordinator.isModalDocked,
                        modalStatsCoordinator.dockedAzimuthDeg,
                    )
                    nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
                    nativeRequestUiPanelVisible()
                    presentation?.showFullDebugStats()
                }
                DebugStatsDisplayMode.CLOSED -> {
                    presentation?.hideFullDebugStats()
                    nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
                    modalPresentation?.dismissModal()
                }
            }
        }
    }

    fun onCompactStatsDismissed() {
        if (modalStatsCoordinator.onCompactStatsDismissed()) {
            nativeSetModalDocked(
                modalStatsCoordinator.isModalDocked,
                modalStatsCoordinator.dockedAzimuthDeg,
            )
        }
    }

    private fun dismissFullStats() {
        presentation?.hideFullDebugStats()
        onFullStatsDismissed()
    }

    fun onFullStatsDismissed() {
        if (modalStatsCoordinator.onFullStatsDismissed()) {
            nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
        }
    }

    fun onModalDismissedFromNative() {
        if (modalStatsCoordinator.onModalDismissedFromNative()) {
            nativeSetModalDocked(
                modalStatsCoordinator.isModalDocked,
                modalStatsCoordinator.dockedAzimuthDeg,
            )
        }
    }

    /**
     * Exibe o modal de Estatísticas Técnicas no ciclo de 3 estados (ou modal frontal avulso).
     */
    fun openDebugStatsModal() {
        cycleDebugStatsMode()
    }

    /**
     * Aplica uma nova trilha de áudio e atualiza a reprodução imediatamente caso ativa.
     */
    fun switchAudioTrack(ordinal: Int) {
        currentAudioTrackOrdinal = ordinal
        nativeSetAudioTrack(ordinal)
        if (currentPlaybackSource != null && lastMediaProgressCurrent > 0f) {
            nativeSeekVideo(lastMediaProgressCurrent)
        }
    }

    /**
     * Exibe o prompt de confirmação de retomada ("Retomar de XX:XX?") no 3º Quad frontal (VRModalPresentation).
     */
    fun openResumePromptModal(
        entry: com.tucavr.history.PlaybackHistory,
        onResume: () -> Unit,
        onRestart: () -> Unit,
    ) {
        runOnUiThread {
            prepareCenteredModal()
            modalPresentation?.showResumePromptModal(entry, onResume, onRestart)
        }
    }

    /**
     * Exibe o modal de confirmação de exclusão no 3º Quad frontal (VRModalPresentation).
     */
    fun openConfirmDeleteModal(
        title: String,
        message: String,
        confirmText: String = localizedContext().getString(R.string.network_delete_server_confirm),
        cancelText: String = localizedContext().getString(R.string.network_delete_server_cancel),
        onCancel: () -> Unit = {},
        onConfirm: () -> Unit,
    ) {
        runOnUiThread {
            prepareCenteredModal()
            modalPresentation?.showConfirmDeleteModal(
                title = title,
                message = message,
                confirmText = confirmText,
                cancelText = cancelText,
                onCancel = onCancel,
                onConfirm = onConfirm,
            )
        }
    }

    /**
     * Exibe o modal de fila de reprodução / playlist no 3º Quad frontal (VRModalPresentation).
     */
    fun openPlaylistModal() {
        runOnUiThread {
            prepareCenteredModal()
            modalPresentation?.showPlaylistModal(playlistQueueManager) { index ->
                playlistQueueManager.skipTo(index)
            }
        }
    }

    /**
     * Inicia a reprodução sequencial de uma playlist.
     */
    fun startPlaylist(
        playlist: Playlist,
        items: List<PlaylistItem>,
        startIndex: Int = 0,
    ) {
        playlistQueueManager.startPlaylist(playlist, items, startIndex)
    }

    /**
     * Toca um item da playlist na sessão OpenXR / Rust.
     */
    fun playPlaylistItem(item: PlaylistItem) {
        CoroutineScope(Dispatchers.Main).launch {
            val smbStore = SmbCredentialStore.getInstance(this@VRActivity)
            val ftpStore = FtpCredentialStore.getInstance(this@VRActivity)
            val sftpStore = SftpCredentialStore.getInstance(this@VRActivity)
            val savedServerDao = AppDatabase.getInstance(this@VRActivity).savedServerDao()
            val source =
                withContext(Dispatchers.IO) {
                    item.toPlaybackSource(smbStore, ftpStore, sftpStore, savedServerDao)
                }
            if (source == null) {
                // Item indisponível (servidor offline / desconhecido). Pular para o próximo sem crashar.
                runOnUiThread {
                    val text = localizedContext().getString(R.string.playlists_item_unavailable, item.title)
                    Toast.makeText(this@VRActivity, text, Toast.LENGTH_SHORT).show()
                    playlistQueueManager.playNext()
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

    fun getBatteryPercent(): Int {
        val intent = registerReceiver(null, android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED))
        val level = intent?.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1) ?: -1
        val scale = intent?.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, -1) ?: -1
        return if (level >= 0 && scale > 0) (level * 100) / scale else 100
    }

    fun isBatteryCharging(): Boolean {
        val intent = registerReceiver(null, android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED))
        val status = intent?.getIntExtra(android.os.BatteryManager.EXTRA_STATUS, -1) ?: -1
        return status == android.os.BatteryManager.BATTERY_STATUS_CHARGING || status == android.os.BatteryManager.BATTERY_STATUS_FULL
    }

    // T6.4: playback SMB (credenciais como parametros separados, ver playSmb()).
    external fun nativePlaySmb(
        host: String,
        port: Int,
        share: String,
        path: String,
        username: String,
        password: String,
        domain: String,
        startTimeSec: Float,
    )

    // T6.1/T6.4: listagem SMB (bloqueante — SEMPRE chamar de uma coroutine em
    // Dispatchers.IO, nunca da UI thread). Retorno: linhas separadas por \n,
    // ou "ERROR:<mensagem>" (ver rust/bridge/src/network.rs).
    external fun nativeSmbListShares(
        host: String,
        port: Int,
        username: String,
        password: String,
        domain: String,
    ): String

    external fun nativeSmbListDirectory(
        host: String,
        port: Int,
        username: String,
        password: String,
        domain: String,
        share: String,
        path: String,
    ): String

    // Poda de pastas vazias (rede): varredura recursiva "esta pasta tem alguma midia
    // reproduzivel?" (ver rust/protocols/src/folder_scan.rs) -- UMA conexao pra toda a
    // subarvore, sem limite de profundidade fixo, com deadline de seguranca de 10s.
    // Chamada BLOQUEANTE (pode levar ate o deadline inteiro) -- SEMPRE de Dispatchers.IO.
    // Retorno: "{0|1}\t{0|1}" (has_media\tcompleted_fully) ou "ERROR:<mensagem>".
    external fun nativeSmbScanFolderHasMedia(
        host: String,
        port: Int,
        username: String,
        password: String,
        domain: String,
        share: String,
        path: String,
        cancelToken: Long,
    ): String

    // T7.1: probe HEAD-based de URL HTTP(S) (bloqueante, mesma ressalva acima).
    // Retorno: "OK\t{seekable 0|1}\t{content_length ou -1}" ou "ERROR:<mensagem>".
    external fun nativeProbeHttpUrl(url: String): String

    // T6.4: playback FTP (credenciais como parametros separados, ver playFtp()).
    external fun nativePlayFtp(
        host: String,
        port: Int,
        path: String,
        username: String,
        password: String,
        startTimeSec: Float,
    )

    // T6.1/T6.4: listagem FTP (bloqueante — SEMPRE de Dispatchers.IO).
    // Retorno: linhas separadas por \n, ou "ERROR:<mensagem>".
    external fun nativeFtpListDirectory(
        host: String,
        port: Int,
        username: String,
        password: String,
        path: String,
    ): String

    // Poda de pastas vazias (rede) — ver comentario em nativeSmbScanFolderHasMedia.
    external fun nativeFtpScanFolderHasMedia(
        host: String,
        port: Int,
        username: String,
        password: String,
        path: String,
        cancelToken: Long,
    ): String

    // T6.4: playback SFTP. `privateKey`: conteudo PEM da chave privada (nao
    // um caminho de arquivo, ver rust/protocols/src/sftp/uri.rs), string
    // vazia = autenticacao por senha.
    external fun nativePlaySftp(
        host: String,
        port: Int,
        path: String,
        username: String,
        password: String,
        privateKey: String,
        expectedFingerprint: String,
        startTimeSec: Float,
    )

    // T6.2/T6.4: listagem SFTP (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeSftpListDirectory(
        host: String,
        port: Int,
        username: String,
        password: String,
        privateKey: String,
        expectedFingerprint: String,
        path: String,
    ): String

    // Poda de pastas vazias (rede) — ver comentario em nativeSmbScanFolderHasMedia.
    external fun nativeSftpScanFolderHasMedia(
        host: String,
        port: Int,
        username: String,
        password: String,
        privateKey: String,
        expectedFingerprint: String,
        path: String,
        cancelToken: Long,
    ): String

    // T6.2 / #57: Consulta host key SFTP para confirmacao TOFU sem autenticar.
    external fun nativeSftpProbeHostKey(
        host: String,
        port: Int,
    ): String

    // Drops the pooled SMB/SFTP/FTP/NFS sessions of a removed server (does not block).
    external fun nativeSmbClosePooledSessions(
        host: String,
        port: Int,
    )

    external fun nativeSftpClosePooledSessions(
        host: String,
        port: Int,
    )

    external fun nativeFtpClosePooledSessions(
        host: String,
        port: Int,
    )

    external fun nativeNfsClosePooledSessions(
        host: String,
        port: Int,
    )

    // T5.1/T5.4: playback NFS
    external fun nativePlayNfs(
        host: String,
        port: Int,
        exportPath: String,
        filePath: String,
        version: Int,
        startTimeSec: Float,
    )

    // T5.2/T5.4: listagem de diretório NFS (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeNfsListDirectory(
        host: String,
        port: Int,
        exportPath: String,
        dirPath: String,
        version: Int,
    ): String

    // Poda de pastas vazias (rede) — ver comentario em nativeSmbScanFolderHasMedia.
    external fun nativeNfsScanFolderHasMedia(
        host: String,
        port: Int,
        exportPath: String,
        dirPath: String,
        version: Int,
        cancelToken: Long,
    ): String

    // T5.2/T5.4: listagem de exports NFS (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeNfsListExports(
        host: String,
        port: Int,
    ): String

    // T3.1/T3.2: playback WebDAV
    external fun nativePlayWebdav(
        host: String,
        port: Int,
        basePath: String,
        filePath: String,
        username: String,
        password: String,
        useHttps: Boolean,
        acceptInvalidCerts: Boolean,
        startTimeSec: Float,
    )

    // T3.1: listagem de diretório WebDAV (bloqueante — SEMPRE de Dispatchers.IO)
    external fun nativeWebdavListDirectory(
        host: String,
        port: Int,
        basePath: String,
        dirPath: String,
        username: String,
        password: String,
        useHttps: Boolean,
        acceptInvalidCerts: Boolean,
    ): String

    // Poda de pastas vazias (rede) — ver comentario em nativeSmbScanFolderHasMedia.
    external fun nativeWebdavScanFolderHasMedia(
        host: String,
        port: Int,
        basePath: String,
        dirPath: String,
        username: String,
        password: String,
        useHttps: Boolean,
        acceptInvalidCerts: Boolean,
        cancelToken: Long,
    ): String

    // T10.1: Varredura de servidores na rede local (bloqueante — SEMPRE de Dispatchers.IO).
    // Retorno: linhas separadas por \n, cada uma com "PROTOCOL\tNAME\tHOST\tPORT\tPATH"
    external fun nativeDiscoveryScan(timeoutMs: Int): String

    // T7.2: Device Description UPnP/DLNA (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeDlnaGetDevice(location: String): String

    // T7.3: Browse ContentDirectory UPnP/DLNA (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeDlnaBrowse(
        controlUrl: String,
        objectId: String,
        startIndex: Int,
        maxCount: Int,
    ): String

    // T8.1/T8.6: Probe de variantes HLS (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeHlsProbeVariants(url: String): String

    // T2.1/T2.6: Probe de representações DASH (bloqueante — SEMPRE de Dispatchers.IO).
    external fun nativeDashProbeRepresentations(url: String): String

    // Network thumbnails: open the remote file once (handle, 0 on failure), then read the metadata
    // wire string and decode one RGBA frame from that same session. Blocking, Dispatchers.IO only.
    // The handle must always be released with nativeThumbnailSessionClose; after a decode its metadata
    // may carry the stereo layout the decoded frame revealed.
    external fun nativeSmbThumbnailOpen(
        host: String,
        port: Int,
        username: String,
        password: String,
        domain: String,
        share: String,
        path: String,
        cancelToken: Long,
    ): Long

    external fun nativeFtpThumbnailOpen(
        host: String,
        port: Int,
        username: String,
        password: String,
        path: String,
        cancelToken: Long,
    ): Long

    external fun nativeSftpThumbnailOpen(
        host: String,
        port: Int,
        username: String,
        password: String,
        privateKey: String,
        expectedFingerprint: String,
        path: String,
        cancelToken: Long,
    ): Long

    external fun nativeNfsThumbnailOpen(
        host: String,
        port: Int,
        exportPath: String,
        filePath: String,
        version: Int,
        cancelToken: Long,
    ): Long

    external fun nativeWebdavThumbnailOpen(
        host: String,
        port: Int,
        basePath: String,
        filePath: String,
        username: String,
        password: String,
        useHttps: Boolean,
        acceptInvalidCerts: Boolean,
        cancelToken: Long,
    ): Long

    external fun nativeThumbnailSessionMetadata(handle: Long): String

    external fun nativeThumbnailSessionDecode(
        handle: Long,
        maxWidth: Int,
        maxHeight: Int,
    ): ByteArray?

    external fun nativeThumbnailSessionClose(handle: Long)

    // Cancela a geração de um thumbnail em andamento associada ao cancelToken
    external fun nativeCancelThumbnailGeneration(cancelToken: Long)

    // Stops the *ScanFolderHasMedia call running with cancelToken (see NativeCancellation).
    external fun nativeCancelFolderScan(cancelToken: Long)

    // Preview de arrasto no seekbar (T-seek-ux): mesma logica das duas
    // funcoes acima, so que devolve N frames concatenados (um a cada
    // intervalSeconds) em vez de 1 — ver core::thumbnail::generate_strip.
    // Retorno: RGBA cru, byteArray.size / (maxWidth*maxHeight*4) frames na
    // ordem do arquivo (posicao do frame i = (i+1)*intervalSeconds), ou
    // null em qualquer falha. So SMB/SFTP tem geracao de thumbnail hoje.
    external fun nativeSmbGenerateThumbnailStrip(
        host: String,
        port: Int,
        username: String,
        password: String,
        domain: String,
        share: String,
        path: String,
        intervalSeconds: Float,
        maxWidth: Int,
        maxHeight: Int,
    ): ByteArray?

    external fun nativeSftpGenerateThumbnailStrip(
        host: String,
        port: Int,
        username: String,
        password: String,
        privateKey: String,
        expectedFingerprint: String,
        path: String,
        intervalSeconds: Float,
        maxWidth: Int,
        maxHeight: Int,
    ): ByteArray?

    // Interrompe uma geracao de tira em andamento (as duas funcoes acima sao
    // bloqueantes/sincronas do lado Rust — cancelar a Job do Kotlin nao as
    // interrompe). Ver VRControlsPresentation.stopScrubPreview().
    external fun nativeCancelScrubStrip()

    // Preview de arrasto renderizado direto sobre o quad do video (T-seek-ux)
    // em modos planos (2D/SBS/OU) — ver VRControlsPresentation.updateScrubPreview.
    // Nao coberto: 360/180 (esfera, sem quad pra sobrepor); nesses modos o
    // painel pequeno de sempre (scrubPreview ImageView) continua sendo usado.
    external fun nativeUpdateScrubOverlay(
        rgba: ByteArray,
        width: Int,
        height: Int,
    )

    external fun nativeSetScrubOverlayVisible(visible: Boolean)

    // Bug de auto-hide durante digitacao (ver showNativeKeyboardFor/
    // hideNativeKeyboard abaixo, e KEYBOARD_ACTIVE em rust/bridge/src/lib.rs):
    // avisa o render loop C++ pra suprimir o fade-out do painel enquanto o
    // teclado nativo estiver aberto.
    external fun nativeSetKeyboardActive(active: Boolean)

    // Fase 0.4 T5: Foveated Rendering. So tem efeito real no caminho Vulkan
    // (padrao de build); GLES aceita a chamada mas nao aplica — ver
    // comentario em native/src/vr_player_app.cpp. Chamada barata (so um
    // atomic no lado Rust), segura direto da UI thread.
    @Deprecated(
        "Overrides granular foveation mode to Auto (4). Use nativeSetFoveationMode instead.",
        replaceWith = ReplaceWith("nativeSetFoveationMode(if (enabled) 4 else 0)"),
    )
    external fun nativeSetFoveationEnabled(enabled: Boolean)

    external fun nativeSetFoveationMode(mode: Int)

    external fun nativeGetFoveationMode(): Int

    external fun nativeSetPauseOnExit(enabled: Boolean)

    // Modo Ambiente: halo de luz atrás da tela, derivado da cor do
    // frame. Vulkan-only, GLES aceita a chamada mas não aplica. Só tem efeito visual
    // com ambiente Void ativo, fora de modos esfera e sem Passthrough ligado.
    external fun nativeSetAmbientMode(enabled: Boolean)

    // RF-ENV-007: Ajuste de Iluminação e Cor do Ambiente (Fase 0.5 §4)
    external fun nativeSetEnvironmentBrightness(brightness: Float)

    external fun nativeSetScreenGlowIntensity(intensity: Float)

    external fun nativeSetColorTemperature(kelvin: Float)

    external fun nativeSetHdrLuminance(luminance: Float)

    external fun nativeSetNightMode(enabled: Boolean)

    // Fase 0.3 Seção 5: Hand Tracking / Gestos (XR_EXT_hand_tracking).
    external fun nativeSetHandTrackingEnabled(enabled: Boolean)

    external fun nativeGetHandTrackingEnabled(): Boolean

    // Fase 0.3 Seção 2: Passthrough / Mixed Reality (Vulkan-only, XR_FB_passthrough).
    external fun nativeSetPassthroughEnabled(enabled: Boolean)

    external fun nativeIsPassthroughSupported(): Boolean

    external fun nativeSetPassthroughStyle(
        opacity: Float,
        edgeRendering: Boolean,
    )

    external fun nativeGetPassthroughOpacity(): Float

    external fun nativeGetPassthroughEdgeRendering(): Boolean

    // Chroma Key e Packed Alpha: recorte de fundo para Passthrough
    external fun nativeSetChromaKeyEnabled(enabled: Boolean)

    external fun nativeGetChromaKeyEnabled(): Boolean

    external fun nativeSetChromaKeyMode(mode: Int)

    external fun nativeGetChromaKeyMode(): Int

    external fun nativeSetChromaKeyColor(color: Int)

    external fun nativeGetChromaKeyColor(): Int

    external fun nativeSetChromaKeySimilarity(similarity: Float)

    external fun nativeGetChromaKeySimilarity(): Float

    external fun nativeSetChromaKeySmoothness(smoothness: Float)

    external fun nativeGetChromaKeySmoothness(): Float

    external fun nativeResetScreenPosition()

    external fun nativeSetBedMode(enabled: Boolean)

    external fun nativeGetBedMode(): Boolean

    external fun nativeRecenter()

    external fun nativeSetScreenTransform(
        posX: Float,
        posY: Float,
        posZ: Float,
        scaleX: Float,
        scaleY: Float,
    )

    external fun nativeSetScreenCurvature(curvature: Float)

    external fun nativeGetScreenCurvature(): Float

    /** Forces the video screen to [width]:[height]; 0 for either follows the content's aspect. Vulkan only. */
    external fun nativeSetScreenAspect(
        width: Int,
        height: Int,
    )

    external fun nativeSetEnvironment(environmentId: String)

    // T13.1: metadados de midia (container/duracao/bitrate/trilhas) pra tela
    // de detalhe do arquivo — bloqueante (probe de container, rede se remoto),
    // SEMPRE de Dispatchers.IO. Retorno: string na gramatica de
    // rust/media-logic/src/metadata_wire.rs, ou "ERROR:<mensagem>" (ver
    // MediaMetadataReader.parse).
    external fun nativeReadMediaMetadata(path: String): String

    external fun nativeSmbReadMetadata(
        host: String,
        port: Int,
        username: String,
        password: String,
        domain: String,
        share: String,
        path: String,
    ): String

    external fun nativeFtpReadMetadata(
        host: String,
        port: Int,
        username: String,
        password: String,
        path: String,
    ): String

    external fun nativeSftpReadMetadata(
        host: String,
        port: Int,
        username: String,
        password: String,
        privateKey: String,
        expectedFingerprint: String,
        path: String,
    ): String

    external fun nativeNfsReadMetadata(
        host: String,
        port: Int,
        exportPath: String,
        filePath: String,
        version: Int,
    ): String

    external fun nativeWebdavReadMetadata(
        host: String,
        port: Int,
        basePath: String,
        filePath: String,
        username: String,
        password: String,
        useHttps: Boolean,
        acceptInvalidCerts: Boolean,
    ): String

    // T13.2: seleciona a trilha de audio pro PROXIMO load — so tem efeito
    // combinada com um play logo em seguida (ver nota em rust/bridge/src/playback_control.rs
    // sobre select_audio_track). Chamada barata (so grava um campo), segura
    // direto da UI thread.
    external fun nativeSetAudioTrack(ordinal: Int)

    external fun nativeSetSpatialAudioMode(mode: Int)

    external fun nativeSetSpatialAudioHeadTracking(enabled: Boolean)

    // T4.4: Modo screen-locked — speakers fixos relativos à tela em vez do espaço absoluto.
    external fun nativeSetAudioScreenLocked(locked: Boolean)

    // Legendas (SRT / WebVTT — Fase 0.2 T9.1-T9.6)
    external fun nativeSetSubtitleTrack(trackIndex: Int)

    external fun nativeUpdateTextSubtitleBitmap(
        seq: Long,
        rgba: ByteArray,
        width: Int,
        height: Int,
    )

    external fun nativeGetSubtitleTrack(): Int

    external fun nativeSetSubtitleOffsetMs(offsetMs: Long)

    external fun nativeGetSubtitleOffsetMs(): Long

    external fun nativeLoadExternalSubtitle(path: String): Boolean

    external fun nativeGetSubtitleTrackCount(): Int

    external fun nativeGetSubtitleTrackInfoWire(): String?

    external fun nativeGetAudioTrackInfoWire(): String?

    // T7.6: idioma do sistema para auto-selecao de faixa embutida.
    external fun nativeSetPreferredSubtitleLanguage(lang: String)

    // T14.1/T14.2: Notifica o pipeline de render nativo (C++/Rust) sobre o nível térmico atual
    external fun nativeSetThermalLevel(level: Int)

    // "Buffer estilo YouTube" (ver media_logic::buffer_gate no lado Rust):
    // RAM total do aparelho, chamado uma vez no startup — escala o teto do
    // buffer profundo pausado pelo dispositivo real em vez de um número
    // fixo cravado pro Quest 3.
    external fun nativeSetDeviceTotalMemoryBytes(bytes: Long)

    // The device's video decoders for the native hardware-decoder fallback (#178), see
    // CodecCapabilityManager.nativeDecoderList.
    external fun nativeSetVideoDecoders(list: String)

    // Painel de Estatísticas Técnicas / Stats for Nerds (ver docs/DEBUGGING.md)
    external fun nativeSetDebugStatsEnabled(enabled: Boolean)

    // N1: Propaga o identificador de sessão ativo para C++ e Rust
    external fun nativeSetSessionId(sessionId: String)

    external fun nativeSetBrowserGeometryMode(isCurved: Boolean)

    external fun nativeSetBrowserActive(active: Boolean)

    // Upscaling de vídeo (Vulkan MQSR / SGSR1): 0=OFF, 1=QUALITY, 2=PERFORMANCE, 3=AUTO
    external fun nativeSetUpscalingMode(mode: Int)

    external fun nativeSetMatchContentFrameRate(enabled: Boolean)

    // Issue #67: Dominant hand mode (0=Auto, 1=Right, 2=Left) and network connect timeout (seconds)
    external fun nativeSetDominantHand(mode: Int)

    external fun nativeSetNetworkConnectTimeoutSecs(seconds: Int)
}
