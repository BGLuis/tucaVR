package com.tucavr

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Build
import android.os.SystemClock
import com.tucavr.debug.VRLog
import com.tucavr.filebrowser.NetworkThumbnailGenerator
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch

/**
 * Ferramenta de debug (ver docs/DEBUGGING.md): troca o ScreenMode de um
 * video JA tocando sem precisar reiniciar o app/relançar o intent, ex.
 * `adb shell am broadcast -a com.tucavr.debug.SET_SCREEN_MODE --ei screen_mode 6`
 * (6 = Sphere180, ver a ordem do enum ScreenMode em vr_player_app.cpp/
 * vr_player_app_vulkan.cpp). So registrado se o app estiver debuggable
 * (`FLAG_DEBUGGABLE` — verdadeiro pro build `debug` do Gradle por
 * padrao) — nunca ativo num APK de release.
 */
class DebugCommandReceiver(private val activity: VRActivity) : BroadcastReceiver() {
    override fun onReceive(
        context: Context,
        intent: Intent,
    ) {
        when (intent.action) {
            ACTION_DEBUG_SET_SCREEN_MODE -> {
                val mode = intent.getIntExtra(VRActivity.EXTRA_SCREEN_MODE, -1)
                if (mode >= 0) activity.nativeSetScreenMode(mode)
            }
            ACTION_DEBUG_CYCLE_SCREEN_MODE -> activity.nativeCycle3DMode()
            ACTION_DEBUG_OPEN_SECOND_SCREEN -> {
                val path = intent.getStringExtra(EXTRA_SECOND_SCREEN_PATH)
                if (!path.isNullOrBlank()) {
                    VRLog.i("debug second screen open: ok=${activity.openSecondScreen(path)}")
                }
            }
            ACTION_DEBUG_CLOSE_SECOND_SCREEN -> activity.closeSecondScreen()
            // Not persisted: places the second screen for captures, like SET_CAMERA_OFFSET.
            ACTION_DEBUG_MOVE_SECOND_SCREEN ->
                if (BuildConfig.GRAPHICS_API == "VULKAN") {
                    activity.nativeSetSecondScreenTransform(
                        intent.getFloatExtra("x", 0f),
                        intent.getFloatExtra("y", 0f),
                        intent.getFloatExtra("z", 0f),
                        intent.getFloatExtra("width", 0f),
                    )
                }
            ACTION_DEBUG_SET_THERMAL_STATUS -> {
                val status = intent.getIntExtra(EXTRA_THERMAL_STATUS, -1)
                if (status >= 0) activity.thermalMonitor.simulateThermalStatus(status)
            }
            ACTION_DEBUG_SET_ENVIRONMENT -> {
                val envId = intent.getStringExtra(VRActivity.EXTRA_ENVIRONMENT_ID)
                if (!envId.isNullOrBlank()) {
                    activity.setVirtualEnvironment(envId)
                }
            }
            ACTION_DEBUG_CAPTURE_FRAME -> {
                val path = intent.getStringExtra(VRActivity.EXTRA_CAPTURE_PATH) ?: "/sdcard/vr-frame-capture.ppm"
                activity.nativeRequestFrameCapture(path)
            }
            ACTION_DEBUG_SET_CAMERA_OFFSET -> {
                val yaw = intent.getFloatExtra("yaw", 0.0f)
                val pitch = intent.getFloatExtra("pitch", 0.0f)
                val roll = intent.getFloatExtra("roll", 0.0f)
                val x = intent.getFloatExtra("x", 0.0f)
                val y = intent.getFloatExtra("y", 0.0f)
                val z = intent.getFloatExtra("z", 0.0f)
                activity.nativeSetDebugCameraOffset(yaw, pitch, roll, x, y, z)
            }
            ACTION_DEBUG_SIMULATE_INPUT -> simulateInput(intent)
            ACTION_DEBUG_LOG_HEAD_POSE ->
                if (BuildConfig.GRAPHICS_API == "VULKAN") {
                    activity.nativeSetHeadPoseLogEnabled(intent.getBooleanExtra("enabled", false))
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
                            ?: activity.nativeSftpProbeHostKey(host, port).takeIf { !it.startsWith("ERROR:") }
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
                    activity.playSftp(server, path)
                }
            }
            // Generates the scrub strip of the current network source, as a seekbar
            // drag does, and logs how long it took: measures the strip from adb without
            // anyone holding the seekbar in the headset.
            ACTION_DEBUG_GENERATE_SCRUB_STRIP -> {
                val source = activity.currentPlaybackSource
                CoroutineScope(Dispatchers.IO).launch {
                    val startedAt = SystemClock.elapsedRealtime()
                    val strip =
                        source?.let { NetworkThumbnailGenerator.getScrubStrip(activity, activity, it) }
                    val elapsedMs = SystemClock.elapsedRealtime() - startedAt
                    VRLog.i("debug scrub strip: ok=${strip != null} ms=$elapsedMs")
                }
            }
        }
    }

    // Drives the interaction code as a controller or a hand would; see docs/DEBUGGING.md for the extras.
    private fun simulateInput(intent: Intent) {
        if (BuildConfig.GRAPHICS_API != "VULKAN") return
        val sourceName = intent.getStringExtra("source")
        // Values of vrplayer::InputSource (native/include/simulated_input.h).
        val source =
            when (sourceName) {
                "off" -> 0
                "controller" -> 1
                "hand" -> 2
                else -> {
                    VRLog.w("debug simulate input: source must be controller, hand or off, not $sourceName")
                    return
                }
            }
        activity.nativeSimulateInput(
            source = source,
            leftHand = intent.getStringExtra("side") == "left",
            x = intent.getFloatExtra("x", Float.NaN),
            y = intent.getFloatExtra("y", Float.NaN),
            z = intent.getFloatExtra("z", Float.NaN),
            yaw = intent.getFloatExtra("yaw", Float.NaN),
            pitch = intent.getFloatExtra("pitch", Float.NaN),
            trigger = intent.getBooleanExtra("trigger", false),
            grip = intent.getFloatExtra("grip", 0f),
            stickX = intent.getFloatExtra("stick_x", 0f),
            stickY = intent.getFloatExtra("stick_y", 0f),
            glideMs = intent.getIntExtra("glide_ms", 0),
            holdMs = intent.getIntExtra("hold_ms", 0),
        )
    }

    fun register() {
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
                addAction(ACTION_DEBUG_SIMULATE_INPUT)
                addAction(ACTION_DEBUG_LOG_HEAD_POSE)
                addAction(ACTION_DEBUG_PLAY_SFTP)
                addAction(ACTION_DEBUG_GENERATE_SCRUB_STRIP)
            }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            activity.registerReceiver(this, filter, Context.RECEIVER_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            activity.registerReceiver(this, filter)
        }
    }

    companion object {
        // Switch the ScreenMode or simulate a thermal status on a video already playing, from adb,
        // without relaunching the autoplay intent (VRActivity.EXTRA_AUTO_PLAY_PATH).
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
        const val ACTION_DEBUG_CAPTURE_FRAME = "com.tucavr.debug.CAPTURE_FRAME"
        const val ACTION_DEBUG_SET_CAMERA_OFFSET = "com.tucavr.debug.SET_CAMERA_OFFSET"

        // Headset checks without a wearer: a simulated controller or hand, and the head pose in logcat.
        const val ACTION_DEBUG_SIMULATE_INPUT = "com.tucavr.debug.SIMULATE_INPUT"
        const val ACTION_DEBUG_LOG_HEAD_POSE = "com.tucavr.debug.LOG_HEAD_POSE"

        // See ACTION_DEBUG_PLAY_SFTP in onReceive: SFTP playback automated over adb, without
        // anyone wearing the headset.
        const val ACTION_DEBUG_PLAY_SFTP = "com.tucavr.debug.PLAY_SFTP"
        const val EXTRA_SFTP_HOST = "host"
        const val EXTRA_SFTP_PORT = "port"
        const val EXTRA_SFTP_PATH = "path"
        const val EXTRA_SFTP_USER = "user"
        const val EXTRA_SFTP_PASSWORD = "password"
        const val ACTION_DEBUG_GENERATE_SCRUB_STRIP = "com.tucavr.debug.GENERATE_SCRUB_STRIP"
    }
}
