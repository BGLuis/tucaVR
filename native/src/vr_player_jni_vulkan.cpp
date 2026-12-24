// vr_player_jni_vulkan.cpp
//
// Funções JNI do caminho Vulkan. Compiladas apenas quando
// VRPLAYER_GRAPHICS_API=VULKAN (guardadas por CMakeLists.txt).
//
// Lógica idêntica a vr_player_app.cpp:100-365 (caminho GLES):
// todas as chamadas delegam para o mesmo bridge Rust (libbridge.so).
// Os dois arquivos existem separados para não criar dependências cruzadas
// entre os dois caminhos (Estágio 6: dois caminhos em paralelo).

#include <jni.h>
#include <android/bitmap.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <vector>
#include <string>
#include "debug_stats.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include "vr_player_ambient.h"
#include "color_grading.h"
#include "dominant_hand.h"
#include "virtual_screen.h"
#include "simulated_input.h"

extern std::string g_sessionId;
extern std::mutex g_sessionIdMutex;

static inline std::string get_current_session_id_vk() {
    std::lock_guard<std::mutex> lock(g_sessionIdMutex);
    return g_sessionId;
}

#define LOGI(fmt, ...) do { \
    std::string _sId = get_current_session_id_vk(); \
    __android_log_print(ANDROID_LOG_INFO, "VRPlayerJNI_VK", "[s:%s] " fmt, _sId.c_str(), ##__VA_ARGS__); \
} while (0)

#define LOGW(fmt, ...) do { \
    std::string _sId = get_current_session_id_vk(); \
    __android_log_print(ANDROID_LOG_WARN, "VRPlayerJNI_VK", "[s:%s] " fmt, _sId.c_str(), ##__VA_ARGS__); \
} while (0)

#define LOGE(fmt, ...) do { \
    std::string _sId = get_current_session_id_vk(); \
    __android_log_print(ANDROID_LOG_ERROR, "VRPlayerJNI_VK", "[s:%s] " fmt, _sId.c_str(), ##__VA_ARGS__); \
} while (0)

// Bridge Rust — mesmas funções do vr_player_app.cpp:48-88.
extern "C" {
    extern void set_session_id(const char* session_id);
    extern void start_video_playback(const char* path, float startTimeSec);
    extern void stop_video_playback();
    // Player handles (#48): the second screen's video-only player.
    extern uint32_t playback_handle_allocate();
    extern uint32_t playback_handle_free(uint32_t handle);
    extern void start_video_playback_handle(uint32_t handle, const char* path, float startTimeSec);
    extern void toggle_play_pause();
    extern void seek_video_playback(float position_seconds);
    extern void set_video_volume(float volume);
    extern void set_playback_speed(float speed);
    extern void cycle_audio_track();
    extern uint32_t cycle_3d_mode();
    extern uint32_t get_3d_mode();
    extern void set_3d_mode(uint32_t mode);
    extern void set_screen_mode_override(int32_t mode);
    extern uint32_t toggle_swap_eyes();
    extern uint32_t get_swap_eyes();
    extern uint32_t toggle_mono_view();
    extern uint32_t get_mono_view();
    extern void set_fisheye_fov(int fov);
    extern void set_keyboard_active(int active);
    // Fase 0.4 T5: Foveated Rendering (implementacao real em
    // vr_player_app_vulkan.cpp, ver ApplyFoveation).
    extern void set_foveation_enabled(uint32_t enabled);
    extern void set_foveation_mode(uint32_t mode);
    extern uint32_t get_foveation_mode();
    // Fase 0.3 Seção 2: Passthrough / Mixed Reality (implementacao real em
    // vr_player_app_vulkan.cpp, ver SetupPassthrough/UpdatePassthrough).
    extern void set_passthrough_enabled(uint32_t enabled);
    extern uint32_t get_passthrough_supported();
    extern void set_passthrough_opacity(float opacity);
    extern float get_passthrough_opacity();
    extern void set_passthrough_edge_rendering(uint32_t enabled);
    extern uint32_t get_passthrough_edge_rendering();
    // Suporte a Chroma Key em tempo real para vídeos 3D / 2D com Passthrough
    extern void set_chroma_key_enabled(uint32_t enabled);
    extern uint32_t get_chroma_key_enabled();
    extern void set_chroma_key_color(uint32_t color);
    extern uint32_t get_chroma_key_color();
    extern void set_chroma_key_similarity(float sim);
    extern float get_chroma_key_similarity();
    extern void set_chroma_key_smoothness(float smooth);
    extern float get_chroma_key_smoothness();
    extern void set_pause_on_exit(uint32_t enabled);
    extern uint32_t get_pause_on_exit();
    // Modo Ambiente: halo de luz ambiente (Vulkan-only)
    extern void set_ambient_mode_enabled(uint32_t enabled);
    extern uint32_t get_ambient_mode_enabled();
    // Upscaling de vídeo (Vulkan-only, MQSR & SGSR1)
    extern void set_upscaling_mode(uint32_t mode);
    extern uint32_t get_upscaling_mode();
    extern void set_match_content_frame_rate(uint32_t enabled);
    // Fase 0.2 T14: Monitoramento Térmico (RNF-PERF-006).
    extern void set_thermal_level(uint32_t level);
    extern uint32_t get_thermal_level();
    // "Buffer estilo YouTube" (ver media_logic::buffer_gate): RAM total do
    // aparelho, pra escalar o teto do buffer profundo pausado por dispositivo
    // em vez de um numero fixo cravado pro Quest 3.
    extern void set_device_total_memory_bytes(uint64_t bytes);
    extern void set_video_decoders(const char* list);
    extern void set_spatial_audio_mode(uint32_t mode);
    extern uint32_t get_spatial_audio_mode();
    extern void set_spatial_audio_head_tracking(uint32_t enabled);
    extern uint32_t get_spatial_audio_head_tracking();
    // T4.4: Screen-locked audio — speakers fixos relativos à tela
    extern void set_audio_screen_locked(uint32_t locked);
    extern uint32_t get_audio_screen_locked();
    extern void set_screen_orientation(float x, float y, float z, float w);
    // Legendas (SRT / WebVTT — Fase 0.2 T9.1-T9.6)
    extern void set_subtitle_track(int32_t track_index);
    extern int32_t get_subtitle_track();
    extern void set_subtitle_offset_ms(int64_t offset_ms);
    extern int64_t get_subtitle_offset_ms();
    extern uint32_t load_external_subtitle(const char* path);
    extern uint32_t get_subtitle_track_count();
    extern char* get_subtitle_track_info_wire();
    extern char* get_audio_track_info_wire();
    extern uint32_t get_active_subtitle_text(char* out_buf, size_t max_len);
    extern void set_preferred_subtitle_language(const char* lang); // T7.6
    extern char* take_last_playback_error();
    extern void request_audio_reopen();
    extern void free_rust_string(char* s);
    extern char* probe_http_url(const char* url);
    // Download Offline (Fase 0.4 Seção 4)
    extern int32_t download_enqueue(const char* id, const char* source_uri, const char* destination_path);
    extern int32_t download_pause(const char* id);
    extern int32_t download_resume(const char* id);
    extern int32_t download_cancel(const char* id);
    extern int32_t download_get_stats(const char* id, uint64_t* out_downloaded, uint64_t* out_total, uint64_t* out_speed_bps, uint32_t* out_state);
    extern void download_set_playback_active(uint32_t active);
    // SMB
    extern void start_smb_playback(const char* host, int32_t port, const char* share,
                                    const char* path, const char* username,
                                    const char* password, const char* domain, float startTimeSec);
    extern char* smb_list_shares(const char* host, int32_t port, const char* username,
                                  const char* password, const char* domain);
    extern char* smb_list_directory(const char* host, int32_t port, const char* username,
                                     const char* password, const char* domain,
                                     const char* share, const char* path);
    // Poda de pastas vazias (rede) — ver comentario em
    // rust/bridge/src/network.rs::smb_scan_folder_has_media.
    extern char* smb_scan_folder_has_media(const char* host, int32_t port, const char* username,
                                            const char* password, const char* domain,
                                            const char* share, const char* path,
                                            uint64_t cancel_token);
    // FTP
    extern void start_ftp_playback(const char* host, int32_t port, const char* path,
                                    const char* username, const char* password, float startTimeSec);
    extern char* ftp_list_directory(const char* host, int32_t port, const char* username,
                                     const char* password, const char* path);
    extern char* ftp_scan_folder_has_media(const char* host, int32_t port, const char* username,
                                            const char* password, const char* path,
                                            uint64_t cancel_token);
    // SFTP
    extern void start_sftp_playback(const char* host, int32_t port, const char* path,
                                     const char* username, const char* password,
                                     const char* private_key, const char* expected_fingerprint,
                                     float startTimeSec);
    extern char* sftp_list_directory(const char* host, int32_t port, const char* username,
                                      const char* password, const char* private_key,
                                      const char* expected_fingerprint, const char* path);
    extern char* sftp_scan_folder_has_media(const char* host, int32_t port, const char* username,
                                             const char* password, const char* private_key,
                                             const char* expected_fingerprint, const char* path,
                                             uint64_t cancel_token);
    extern char* sftp_probe_host_key(const char* host, int32_t port);
    extern void smb_close_pooled_sessions(const char* host, int32_t port);
    extern void sftp_close_pooled_sessions(const char* host, int32_t port);
    extern void ftp_close_pooled_sessions(const char* host, int32_t port);
    extern void nfs_close_pooled_sessions(const char* host, int32_t port);
    // NFS
    extern void start_nfs_playback(const char* host, int32_t port, const char* export_path,
                                    const char* file_path, int32_t version, float startTimeSec);
    extern char* nfs_list_directory(const char* host, int32_t port, const char* export_path,
                                     const char* dir_path, int32_t version);
    extern char* nfs_list_exports(const char* host, int32_t port);
    extern char* nfs_scan_folder_has_media(const char* host, int32_t port, const char* export_path,
                                            const char* dir_path, int32_t version,
                                            uint64_t cancel_token);
    // WebDAV
    extern void start_webdav_playback(const char* host, int32_t port, const char* base_path,
                                      const char* file_path, const char* username,
                                      const char* password, int32_t use_https,
                                      int32_t accept_invalid_certs, float startTimeSec);
    extern char* webdav_list_directory(const char* host, int32_t port, const char* base_path,
                                       const char* dir_path, const char* username,
                                       const char* password, int32_t use_https,
                                       int32_t accept_invalid_certs);
    extern char* webdav_scan_folder_has_media(const char* host, int32_t port, const char* base_path,
                                               const char* dir_path, const char* username,
                                               const char* password, int32_t use_https,
                                               int32_t accept_invalid_certs,
                                               uint64_t cancel_token);
    // Descoberta Automática (mDNS + SSDP)
    extern char* discovery_scan_network(uint32_t timeout_ms);
    // DLNA
    extern char* dlna_get_device_description(const char* location);
    extern char* dlna_browse_directory(const char* control_url, const char* object_id, uint32_t start_index, uint32_t max_count);
    // HLS
    extern char* hls_probe_variants(const char* url);
    // DASH
    extern char* dash_probe_representations(const char* url);
    // Network thumbnails: one remote open per video (session handle, 0 on failure), then metadata
    // and decode from the same session -- see rust/bridge/src/thumbnails.rs.
    extern uint64_t smb_thumbnail_open(const char* host, int32_t port, const char* username,
                                       const char* password, const char* domain, const char* share,
                                       const char* path, uint64_t cancel_token);
    extern uint64_t ftp_thumbnail_open(const char* host, int32_t port, const char* username,
                                       const char* password, const char* path, uint64_t cancel_token);
    extern uint64_t sftp_thumbnail_open(const char* host, int32_t port, const char* username,
                                        const char* password, const char* private_key,
                                        const char* expected_fingerprint, const char* path,
                                        uint64_t cancel_token);
    extern uint64_t nfs_thumbnail_open(const char* host, int32_t port, const char* export_path,
                                       const char* file_path, int32_t version, uint64_t cancel_token);
    extern uint64_t webdav_thumbnail_open(const char* host, int32_t port, const char* base_path,
                                          const char* file_path, const char* username,
                                          const char* password, int32_t use_https,
                                          int32_t accept_invalid_certs, uint64_t cancel_token);
    extern char* thumbnail_session_metadata(uint64_t handle);
    extern uint8_t* thumbnail_session_decode(uint64_t handle, uint32_t max_width, uint32_t max_height,
                                             uint32_t* out_width, uint32_t* out_height, size_t* out_len);
    extern void thumbnail_session_close(uint64_t handle);
    extern void cancel_thumbnail_generation(uint64_t cancel_token);
    extern void cancel_folder_scan(uint64_t cancel_token);
    extern void free_rust_thumbnail_buffer(uint8_t* ptr, size_t len);
    // Preview de arrasto no seekbar (T-seek-ux) — mesmo contrato de
    // vr_player_app.cpp: trilha de thumbnails em vez de 1 so, ver
    // core::thumbnail::generate_strip em rust/bridge/src/thumbnails.rs.
    extern uint8_t* smb_generate_thumbnail_strip(const char* host, int32_t port, const char* username,
                                                  const char* password, const char* domain, const char* share,
                                                  const char* path, float interval_secs,
                                                  uint32_t max_width, uint32_t max_height,
                                                  uint32_t* out_width, uint32_t* out_height,
                                                  size_t* out_count, size_t* out_len);
    extern uint8_t* sftp_generate_thumbnail_strip(const char* host, int32_t port, const char* username,
                                                   const char* password, const char* private_key,
                                                   const char* expected_fingerprint, const char* path,
                                                   float interval_secs, uint32_t max_width, uint32_t max_height,
                                                   uint32_t* out_width, uint32_t* out_height,
                                                   size_t* out_count, size_t* out_len);
    extern void free_rust_thumbnail_strip(uint8_t* ptr, size_t len);
    // Interrompe uma geracao de tira em andamento — ver comentario em
    // rust/bridge/src/thumbnails.rs::cancel_thumbnail_strip_generation.
    extern void cancel_thumbnail_strip_generation();
    // T13.1/T13.2: metadados de midia + selecao de trilha de audio — mesmo
    // contrato de vr_player_app.cpp (ver rust/media_logic/src/metadata_wire.rs).
    extern char* read_media_metadata(const char* path);
    extern char* smb_read_metadata(const char* host, int32_t port, const char* username,
                                    const char* password, const char* domain, const char* share,
                                    const char* path);
    extern char* ftp_read_metadata(const char* host, int32_t port, const char* username,
                                    const char* password, const char* path);
    extern char* sftp_read_metadata(const char* host, int32_t port, const char* username,
                                     const char* password, const char* private_key,
                                     const char* expected_fingerprint, const char* path);
    extern char* nfs_read_metadata(const char* host, int32_t port, const char* export_path,
                                    const char* file_path, int32_t version);
    extern char* webdav_read_metadata(const char* host, int32_t port, const char* base_path,
                                       const char* file_path, const char* username,
                                       const char* password, int32_t use_https,
                                       int32_t accept_invalid_certs);
    extern void set_desired_audio_track(uint32_t ordinal);
    extern void set_network_connect_timeout_secs(uint32_t secs);
}

// Captura de frame no caminho Vulkan (coordenada com loop de render em vr_player_app_vulkan.cpp).
extern std::atomic<bool> g_captureRequested;
extern std::string g_capturePath;
extern std::mutex g_capturePathMutex;

extern std::atomic<bool> g_browserCurvedGeometry;
extern std::atomic<bool> g_browserActive;

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetBrowserGeometryMode(JNIEnv*, jobject, jboolean isCurved) {
    g_browserCurvedGeometry.store(isCurved == JNI_TRUE, std::memory_order_relaxed);
    LOGI("nativeSetBrowserGeometryMode: isCurved=%d", (int)(isCurved == JNI_TRUE));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetBrowserActive(JNIEnv*, jobject, jboolean active) {
    g_browserActive.store(active == JNI_TRUE, std::memory_order_relaxed);
    LOGI("nativeSetBrowserActive: active=%d", (int)(active == JNI_TRUE));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSessionId(JNIEnv* env, jobject, jstring jSessionId) {
    if (jSessionId) {
        const char* s = env->GetStringUTFChars(jSessionId, nullptr);
        {
            std::lock_guard<std::mutex> lock(g_sessionIdMutex);
            g_sessionId = (s && s[0] != '\0') ? s : "--------";
        }
        set_session_id(s);
        env->ReleaseStringUTFChars(jSessionId, s);
    } else {
        {
            std::lock_guard<std::mutex> lock(g_sessionIdMutex);
            g_sessionId = "--------";
        }
        set_session_id("");
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestFrameCapture(JNIEnv* env, jobject, jstring path) {
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    {
        std::lock_guard<std::mutex> lock(g_capturePathMutex);
        g_capturePath = pathStr;
    }
    env->ReleaseStringUTFChars(path, pathStr);
    g_captureRequested = true;
    LOGI("nativeRequestFrameCapture: %s", g_capturePath.c_str());
}

extern std::atomic<float> g_debugCameraYaw;
extern std::atomic<float> g_debugCameraPitch;
extern std::atomic<float> g_debugCameraRoll;
extern std::atomic<float> g_debugCameraX;
extern std::atomic<float> g_debugCameraY;
extern std::atomic<float> g_debugCameraZ;

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDebugCameraOffset(
    JNIEnv*, jobject, jfloat yawDeg, jfloat pitchDeg, jfloat rollDeg, jfloat x, jfloat y, jfloat z) {
    constexpr float kDegToRad = 3.14159265f / 180.0f;
    g_debugCameraYaw.store(yawDeg * kDegToRad);
    g_debugCameraPitch.store(pitchDeg * kDegToRad);
    g_debugCameraRoll.store(rollDeg * kDegToRad);
    g_debugCameraX.store(x);
    g_debugCameraY.store(y);
    g_debugCameraZ.store(z);
    LOGI("nativeSetDebugCameraOffset: yaw=%.1f deg, pitch=%.1f deg, roll=%.1f deg, pos=(%.2f, %.2f, %.2f)",
         yawDeg, pitchDeg, rollDeg, x, y, z);
}

extern std::atomic<bool> g_logHeadPose;

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetHeadPoseLogEnabled(JNIEnv*, jobject, jboolean enabled) {
    g_logHeadPose.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

extern std::atomic<bool> g_simulatedInputEngaged;
extern std::mutex g_simulatedInputMutex;
extern std::deque<vrplayer::SimulatedInputCommand> g_simulatedInputCommands;

// source: a vrplayer::InputSource value. A NaN ray field keeps the ray's current value.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSimulateInput(
    JNIEnv*, jobject, jint source, jboolean leftHand, jfloat x, jfloat y, jfloat z, jfloat yawDeg, jfloat pitchDeg,
    jboolean trigger, jfloat grip, jfloat stickX, jfloat stickY, jint glideMs, jint holdMs) {
    vrplayer::SimulatedInputCommand command;
    command.source = static_cast<vrplayer::InputSource>(source);
    command.leftHand = leftHand == JNI_TRUE;
    command.ray = {{x, y, z}, yawDeg, pitchDeg};
    command.trigger = trigger == JNI_TRUE;
    command.grip = grip;
    command.stick = {stickX, stickY};
    command.glideMs = glideMs;
    command.holdMs = holdMs;
    std::lock_guard<std::mutex> lock(g_simulatedInputMutex);
    g_simulatedInputCommands.push_back(command);
    g_simulatedInputEngaged.store(true, std::memory_order_release);
}

// Preview de arrasto sobre o quad do video — estado compartilhado com o loop
// de render em vr_player_app_vulkan.cpp (extern, nao static: unica excecao a
// separacao "JNI so delega pro bridge Rust" do topo deste arquivo — os bytes
// crus do preview nao tem por que passar pelo Rust so pra voltar pro C++ sem
// nenhum processamento; ver comentario simetrico em vr_player_app_vulkan.cpp
// junto da definicao). So tipos simples cruzam a fronteira (atomic/vector),
// nenhum tipo de Vulkan/OpenXR — mantem este arquivo leve de incluir.
extern std::atomic<bool> g_scrubOverlayDirty;
extern std::atomic<bool> g_scrubOverlayVisible;
extern std::vector<uint8_t> g_scrubOverlayRgba;
extern uint32_t g_scrubOverlayWidth;
extern uint32_t g_scrubOverlayHeight;
extern std::mutex g_scrubOverlayMutex;
extern std::atomic<uint64_t> g_textSubtitleSeq;
extern std::atomic<bool> g_textSubtitleDirty;
extern std::vector<uint8_t> g_textSubtitleRgba;
extern uint32_t g_textSubtitleWidth;
extern uint32_t g_textSubtitleHeight;
extern uint64_t g_textSubtitleReadySeq;
extern std::mutex g_textSubtitleMutex;
extern std::atomic<bool> g_requestUiPanelVisible;
extern std::atomic<bool> g_requestUiPanelHidden;
extern std::atomic<bool> g_requestControlsPanelVisible;
extern std::atomic<bool> g_stopVideoRequested;
extern std::atomic<bool> g_newVideoSessionRequested;
extern std::atomic<uint32_t> g_secondScreenHandle;
extern std::atomic<uint32_t> g_secondScreenGeneration;
extern std::atomic<bool> g_secondScreenTransformRequested;
extern std::atomic<float> g_requestedSecondScreenPosX;
extern std::atomic<float> g_requestedSecondScreenPosY;
extern std::atomic<float> g_requestedSecondScreenPosZ;
extern std::atomic<float> g_requestedSecondScreenBoundWidth;
extern std::atomic<bool> g_modalPanelActive;
extern std::atomic<bool> g_modalPanelShowRequested;
extern std::atomic<bool> g_modalPanelHideRequested;
extern std::atomic<bool> g_modalDocked;
extern std::atomic<float> g_modalDockedAzimuth;
extern std::atomic<bool> g_statsFullActive;
extern std::atomic<float> g_uiCylinderRadius;
extern std::atomic<float> g_uiCylinderCentralAngle;
extern std::atomic<bool> g_byButtonAsBack;
extern std::atomic<bool> g_hoverHapticsEnabled;
extern std::atomic<bool> g_directVideoLayerEnabled;

// Fase 0.3 Seção 8: Fotos 360° e 3D estéreo (T8.3, T8.4)
extern std::atomic<bool> g_photoDirty;
extern std::atomic<bool> g_photoActive;
extern std::vector<uint8_t> g_photoRgba;
extern uint32_t g_photoWidth;
extern uint32_t g_photoHeight;
extern uint32_t g_photoScreenMode;
extern std::atomic<float> g_photoZoom;
extern std::atomic<float> g_photoPanX;
extern std::atomic<float> g_photoPanY;
extern std::mutex g_photoMutex;

// Reads the Bitmap's pixels in place, so the image is copied once (into g_photoRgba) instead of first into a
// Java-heap byte[] that an 8192x8192 still (256 MiB) would not fit in. Returns false when the photo was not taken.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeLoadPhotoBitmap(JNIEnv* env, jobject, jobject bitmap, jint screenMode) {
    AndroidBitmapInfo info{};
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS) {
        LOGE("nativeLoadPhotoBitmap: AndroidBitmap_getInfo failed");
        return JNI_FALSE;
    }
    if (info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 || (info.flags & ANDROID_BITMAP_FLAGS_IS_HARDWARE) != 0 ||
        info.width == 0 || info.height == 0 || info.stride < info.width * 4) {
        LOGE("nativeLoadPhotoBitmap: unsupported bitmap %ux%u format=%d flags=0x%x stride=%u",
             info.width, info.height, info.format, info.flags, info.stride);
        return JNI_FALSE;
    }
    const size_t rowBytes = static_cast<size_t>(info.width) * 4;
    std::vector<uint8_t> buf(rowBytes * info.height);
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) {
        LOGE("nativeLoadPhotoBitmap: AndroidBitmap_lockPixels failed");
        return JNI_FALSE;
    }
    if (pixels == nullptr) {
        AndroidBitmap_unlockPixels(env, bitmap);
        LOGE("nativeLoadPhotoBitmap: AndroidBitmap_lockPixels returned no pixels");
        return JNI_FALSE;
    }
    const auto* src = static_cast<const uint8_t*>(pixels);
    if (info.stride == rowBytes) {
        std::memcpy(buf.data(), src, buf.size());
    } else {
        for (uint32_t y = 0; y < info.height; ++y) {
            std::memcpy(buf.data() + y * rowBytes, src + static_cast<size_t>(y) * info.stride, rowBytes);
        }
    }
    AndroidBitmap_unlockPixels(env, bitmap);
    {
        std::lock_guard<std::mutex> lock(g_photoMutex);
        g_photoRgba = std::move(buf);
        g_photoWidth = info.width;
        g_photoHeight = info.height;
        g_photoScreenMode = static_cast<uint32_t>(screenMode);
    }
    g_photoActive.store(true);
    g_photoDirty.store(true);
    LOGI("nativeLoadPhotoBitmap: photo %ux%u loaded, screenMode=%d", info.width, info.height, screenMode);
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeClearPhoto(JNIEnv*, jobject) {
    {
        std::lock_guard<std::mutex> lock(g_photoMutex);
        std::vector<uint8_t>().swap(g_photoRgba);  // clear() would keep the still's capacity (256 MiB at 8K)
        g_photoWidth = 0;
        g_photoHeight = 0;
        g_photoScreenMode = 0;
    }
    g_photoActive.store(false);
    g_photoDirty.store(true);
    LOGI("nativeClearPhoto: foto descarregada");
}

extern "C" {
__attribute__((weak)) int32_t load_video_lut_cube(const uint8_t* data, size_t len);
__attribute__((weak)) void clear_video_lut();
__attribute__((weak)) uint64_t get_video_lut_generation();
__attribute__((weak)) int32_t copy_video_lut_rgba8(uint8_t* out_buf, size_t capacity, uint32_t* out_size);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeLoadVideoLut(JNIEnv* env, jobject, jbyteArray data) {
    if (data == nullptr) {
        return JNI_FALSE;
    }
    jsize len = env->GetArrayLength(data);
    if (len <= 0) {
        return JNI_FALSE;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    env->GetByteArrayRegion(data, 0, len, reinterpret_cast<jbyte*>(buf.data()));

    if (load_video_lut_cube != nullptr) {
        int32_t res = load_video_lut_cube(buf.data(), buf.size());
        LOGI("nativeLoadVideoLut: %d bytes, resultado=%d", (int)len, (int)res);
        return (res > 0) ? JNI_TRUE : JNI_FALSE;
    }
    LOGW("nativeLoadVideoLut: load_video_lut_cube nao disponivel");
    return JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeClearVideoLut(JNIEnv*, jobject) {
    if (clear_video_lut != nullptr) {
        clear_video_lut();
        LOGI("nativeClearVideoLut: LUT limpa");
    } else {
        LOGW("nativeClearVideoLut: clear_video_lut nao disponivel");
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPhotoZoom(JNIEnv*, jobject, jfloat zoom) {
    g_photoZoom.store(static_cast<float>(zoom));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPhotoPan(JNIEnv*, jobject, jfloat panX, jfloat panY) {
    g_photoPanX.store(static_cast<float>(panX));
    g_photoPanY.store(static_cast<float>(panY));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeStopVideo(JNIEnv*, jobject) {
    stop_video_playback();
    g_stopVideoRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestUiPanelVisible(JNIEnv*, jobject) {
    g_requestUiPanelVisible.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestUiPanelHidden(JNIEnv*, jobject) {
    g_requestUiPanelHidden.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestControlsPanelVisible(JNIEnv*, jobject) {
    g_requestControlsPanelVisible.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeShowModalPanel(JNIEnv*, jobject) {
    g_modalPanelShowRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeHideModalPanel(JNIEnv*, jobject) {
    g_modalPanelHideRequested.store(true);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeIsModalActive(JNIEnv*, jobject) {
    return g_modalPanelActive.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetModalDocked(JNIEnv*, jobject, jboolean docked, jfloat azimuthDeg) {
    g_modalDocked.store(docked == JNI_TRUE);
    g_modalDockedAzimuth.store(static_cast<float>(azimuthDeg));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFullStatsActive(JNIEnv*, jobject, jboolean active) {
    g_statsFullActive.store(active == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetUiPanelGeometry(JNIEnv*, jobject, jfloat radius, jfloat centralAngleDeg) {
    g_uiCylinderRadius.store(static_cast<float>(radius));
    float angleRad = static_cast<float>(centralAngleDeg) * (3.14159265358979323846f / 180.0f);
    g_uiCylinderCentralAngle.store(angleRad);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetByButtonAsBack(JNIEnv*, jobject, jboolean enabled) {
    g_byButtonAsBack.store(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetHoverHapticsEnabled(JNIEnv*, jobject, jboolean enabled) {
    g_hoverHapticsEnabled.store(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDirectVideoLayerEnabled(JNIEnv*, jobject, jboolean enabled) {
    g_directVideoLayerEnabled.store(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeUpdateScrubOverlay(JNIEnv* env, jobject, jbyteArray rgba, jint width, jint height) {
    jsize len = env->GetArrayLength(rgba);
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    env->GetByteArrayRegion(rgba, 0, len, reinterpret_cast<jbyte*>(buf.data()));
    {
        std::lock_guard<std::mutex> lock(g_scrubOverlayMutex);
        g_scrubOverlayRgba = std::move(buf);
        g_scrubOverlayWidth = static_cast<uint32_t>(width);
        g_scrubOverlayHeight = static_cast<uint32_t>(height);
    }
    g_scrubOverlayDirty = true;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOGI("nativeUpdateScrubOverlay: primeira chamada, %dx%d, %d bytes", width, height, (int)len);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScrubOverlayVisible(JNIEnv* env, jobject, jboolean visible) {
    g_scrubOverlayVisible = (visible == JNI_TRUE);
    LOGI("nativeSetScrubOverlayVisible: %d", (int)(visible == JNI_TRUE));
}

// Helper: converte char* alocado pelo Rust para jstring e libera o original.
static jstring RustStringToJStringAndFree(JNIEnv* env, char* rustStr) {
    if (!rustStr) return env->NewStringUTF("ERROR:null");
    jstring result = env->NewStringUTF(rustStr);
    free_rust_string(rustStr);
    return result;
}

// Helper: converte o buffer RGBA alocado pelo Rust para jbyteArray e libera
// o original — mesma logica de vr_player_app.cpp.
static jbyteArray RustThumbnailToJByteArrayAndFree(JNIEnv* env, uint8_t* data, size_t len) {
    if (!data) return nullptr;
    jbyteArray result = env->NewByteArray((jsize)len);
    env->SetByteArrayRegion(result, 0, (jsize)len, reinterpret_cast<jbyte*>(data));
    free_rust_thumbnail_buffer(data, len);
    return result;
}

// Mesma logica acima, pro alocador da trilha de thumbnails (free_rust_thumbnail_strip
// em vez de free_rust_thumbnail_buffer — capacidades diferentes do lado Rust,
// nao da pra misturar).
static jbyteArray RustThumbnailStripToJByteArrayAndFree(JNIEnv* env, uint8_t* data, size_t len) {
    if (!data) return nullptr;
    jbyteArray result = env->NewByteArray((jsize)len);
    env->SetByteArrayRegion(result, 0, (jsize)len, reinterpret_cast<jbyte*>(data));
    free_rust_thumbnail_strip(data, len);
    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayVideo(JNIEnv* env, jobject, jstring path, jfloat startTimeSec) {
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    start_video_playback(pathStr, startTimeSec);
    env->ReleaseStringUTFChars(path, pathStr);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

// Second screen (#49): starts `path` on the second player, allocating its handle on first use; a second call while it
// is open replaces the source. False when no player handle is free.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeOpenSecondScreen(JNIEnv* env, jobject, jstring path) {
    uint32_t handle = g_secondScreenHandle.load();
    if (handle == vrplayer::kInvalidPlayerHandle) {
        handle = playback_handle_allocate();
        if (handle == vrplayer::kInvalidPlayerHandle) {
            LOGW("nativeOpenSecondScreen: no free player handle");
            return JNI_FALSE;
        }
    }
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    start_video_playback_handle(handle, pathStr, 0.0f);
    env->ReleaseStringUTFChars(path, pathStr);
    g_secondScreenHandle.store(handle);
    g_secondScreenGeneration.fetch_add(1);
    LOGI("nativeOpenSecondScreen: handle=%u", handle);
    return JNI_TRUE;
}

// Frees the second player's handle, which stops it and releases its decoder in the background; the render thread
// drops the screen's frames on the generation change.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCloseSecondScreen(JNIEnv*, jobject) {
    const uint32_t handle = g_secondScreenHandle.exchange(vrplayer::kInvalidPlayerHandle);
    if (handle == vrplayer::kInvalidPlayerHandle) {
        return;
    }
    playback_handle_free(handle);
    g_secondScreenGeneration.fetch_add(1);
    LOGI("nativeCloseSecondScreen: handle=%u freed", handle);
}

// boundWidth <= 0 places the second screen beside the main one.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSecondScreenTransform(JNIEnv*, jobject, jfloat posX, jfloat posY, jfloat posZ,
                                                          jfloat boundWidth) {
    g_requestedSecondScreenPosX.store(static_cast<float>(posX));
    g_requestedSecondScreenPosY.store(static_cast<float>(posY));
    g_requestedSecondScreenPosZ.store(static_cast<float>(posZ));
    g_requestedSecondScreenBoundWidth.store(static_cast<float>(boundWidth));
    g_secondScreenTransformRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeTogglePlayPause(JNIEnv*, jobject) {
    toggle_play_pause();
    g_requestControlsPanelVisible.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeTakeLastPlaybackError(JNIEnv* env, jobject) {
    char* rustStr = take_last_playback_error();
    if (!rustStr) return nullptr;
    jstring result = env->NewStringUTF(rustStr);
    free_rust_string(rustStr);
    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestAudioReopen(JNIEnv*, jobject) {
    request_audio_reopen();
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSeekVideo(JNIEnv*, jobject, jfloat positionSeconds) {
    seek_video_playback(positionSeconds);
    g_requestControlsPanelVisible.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetVolume(JNIEnv*, jobject, jfloat volume) {
    set_video_volume(volume);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSpeed(JNIEnv*, jobject, jfloat speed) {
    set_playback_speed(speed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCycleAudioTrack(JNIEnv*, jobject) {
    cycle_audio_track();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeCycle3DMode(JNIEnv*, jobject) {
    return (jint)cycle_3d_mode();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGet3DMode(JNIEnv*, jobject) {
    return (jint)get_3d_mode();
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenMode(JNIEnv*, jobject, jint mode) {
    set_3d_mode((uint32_t)mode);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenModeOverride(JNIEnv*, jobject, jint mode) {
    set_screen_mode_override((int32_t)mode);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeToggleSwapEyes(JNIEnv*, jobject) {
    return (jint)toggle_swap_eyes();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetSwapEyes(JNIEnv*, jobject) {
    return (jboolean)(get_swap_eyes() != 0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeToggleMonoView(JNIEnv*, jobject) {
    return (jboolean)(toggle_mono_view() != 0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetMonoView(JNIEnv*, jobject) {
    return (jboolean)(get_mono_view() != 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFisheyeFov(JNIEnv*, jobject, jint fov) {
    set_fisheye_fov(static_cast<int>(fov));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetKeyboardActive(JNIEnv*, jobject, jboolean active) {
    set_keyboard_active(active ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFoveationEnabled(JNIEnv*, jobject, jboolean enabled) {
    set_foveation_enabled(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFoveationMode(JNIEnv*, jobject, jint mode) {
    set_foveation_mode(static_cast<uint32_t>(mode));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGetFoveationMode(JNIEnv*, jobject) {
    return static_cast<jint>(get_foveation_mode());
}

extern std::atomic<bool> g_resetScreenPositionRequested;
extern std::atomic<bool> g_bedModeEnabled;
extern std::atomic<int32_t> g_dominantHandMode;
extern std::atomic<bool> g_recenterRequested;
extern std::atomic<float> g_screenCurvature;
extern std::atomic<bool> g_screenCurvatureDirty;
extern std::atomic<uint64_t> g_screenAspect;
extern std::atomic<bool> g_screenAspectDirty;
extern std::atomic<bool> g_setScreenTransformRequested;
extern std::atomic<float> g_requestedScreenPosX;
extern std::atomic<float> g_requestedScreenPosY;
extern std::atomic<float> g_requestedScreenPosZ;
extern std::atomic<float> g_requestedScreenScaleX;
extern std::atomic<float> g_requestedScreenScaleY;
extern std::atomic<bool> g_environmentChangeRequested;
extern char g_requestedEnvironmentId[64];
extern std::mutex g_environmentMutex;

// Fase 0.3 Seção 2: Passthrough / Mixed Reality.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPassthroughEnabled(JNIEnv*, jobject, jboolean enabled) {
    set_passthrough_enabled(enabled ? 1 : 0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeIsPassthroughSupported(JNIEnv*, jobject) {
    return get_passthrough_supported() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPassthroughStyle(JNIEnv*, jobject, jfloat opacity, jboolean edgeRendering) {
    set_passthrough_opacity(static_cast<float>(opacity));
    set_passthrough_edge_rendering(edgeRendering ? 1 : 0);
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_tucavr_VRActivity_nativeGetPassthroughOpacity(JNIEnv*, jobject) {
    return static_cast<jfloat>(get_passthrough_opacity());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetPassthroughEdgeRendering(JNIEnv*, jobject) {
    return get_passthrough_edge_rendering() ? JNI_TRUE : JNI_FALSE;
}

// Suporte a Chroma Key e Packed Alpha em tempo real para vídeos 3D / 2D com Passthrough
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetChromaKeyEnabled(JNIEnv*, jobject, jboolean enabled) {
    if (enabled) {
        // Preserva o modo 2 (Packed Alpha) caso já esteja ativo, evitando sobrescrita indevida
        if (get_chroma_key_enabled() != 2) {
            set_chroma_key_enabled(1);
        }
    } else {
        set_chroma_key_enabled(0);
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetChromaKeyEnabled(JNIEnv*, jobject) {
    return get_chroma_key_enabled() != 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetChromaKeyMode(JNIEnv*, jobject, jint mode) {
    set_chroma_key_enabled(static_cast<uint32_t>(mode));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGetChromaKeyMode(JNIEnv*, jobject) {
    return static_cast<jint>(get_chroma_key_enabled());
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetChromaKeyColor(JNIEnv*, jobject, jint color) {
    set_chroma_key_color(static_cast<uint32_t>(color));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGetChromaKeyColor(JNIEnv*, jobject) {
    return static_cast<jint>(get_chroma_key_color());
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetChromaKeySimilarity(JNIEnv*, jobject, jfloat similarity) {
    set_chroma_key_similarity(static_cast<float>(similarity));
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_tucavr_VRActivity_nativeGetChromaKeySimilarity(JNIEnv*, jobject) {
    return static_cast<jfloat>(get_chroma_key_similarity());
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetChromaKeySmoothness(JNIEnv*, jobject, jfloat smoothness) {
    set_chroma_key_smoothness(static_cast<float>(smoothness));
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_tucavr_VRActivity_nativeGetChromaKeySmoothness(JNIEnv*, jobject) {
    return static_cast<jfloat>(get_chroma_key_smoothness());
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeResetScreenPosition(JNIEnv*, jobject) {
    g_resetScreenPositionRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetBedMode(JNIEnv*, jobject, jboolean enabled) {
    g_bedModeEnabled.store(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetBedMode(JNIEnv*, jobject) {
    return g_bedModeEnabled.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDominantHand(JNIEnv*, jobject, jint mode) {
    g_dominantHandMode.store(static_cast<int32_t>(vrplayer::SanitizeDominantHandMode(static_cast<int32_t>(mode))));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetNetworkConnectTimeoutSecs(JNIEnv*, jobject, jint secs) {
    set_network_connect_timeout_secs(static_cast<uint32_t>(secs < 0 ? 0 : secs));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRecenter(JNIEnv*, jobject) {
    g_recenterRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenTransform(
    JNIEnv*, jobject, jfloat posX, jfloat posY, jfloat posZ, jfloat scaleX, jfloat scaleY) {
    g_requestedScreenPosX.store(static_cast<float>(posX));
    g_requestedScreenPosY.store(static_cast<float>(posY));
    g_requestedScreenPosZ.store(static_cast<float>(posZ));
    g_requestedScreenScaleX.store(static_cast<float>(scaleX));
    g_requestedScreenScaleY.store(static_cast<float>(scaleY));
    g_setScreenTransformRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenCurvature(JNIEnv*, jobject, jfloat curvature) {
    g_screenCurvature.store(std::clamp(static_cast<float>(curvature), 0.0f, 1.0f));
    g_screenCurvatureDirty.store(true);
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_tucavr_VRActivity_nativeGetScreenCurvature(JNIEnv*, jobject) {
    return g_screenCurvature.load();
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenAspect(JNIEnv*, jobject, jint width, jint height) {
    const uint64_t packed = (width > 0 && height > 0)
                                ? (static_cast<uint64_t>(static_cast<uint32_t>(width)) << 32) | static_cast<uint32_t>(height)
                                : 0;
    g_screenAspect.store(packed);
    g_screenAspectDirty.store(true);
}

extern std::atomic<bool> g_introActive;

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetIntroActive(JNIEnv*, jobject, jboolean active) {
    g_introActive.store(active == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetEnvironment(JNIEnv* env, jobject, jstring environmentId) {
    if (!environmentId) return;
    const char* envStr = env->GetStringUTFChars(environmentId, nullptr);
    if (envStr) {
        {
            std::lock_guard<std::mutex> lock(g_environmentMutex);
            strncpy(g_requestedEnvironmentId, envStr, sizeof(g_requestedEnvironmentId) - 1);
            g_requestedEnvironmentId[sizeof(g_requestedEnvironmentId) - 1] = '\0';
        }
        env->ReleaseStringUTFChars(environmentId, envStr);
        g_environmentChangeRequested.store(true);
    }
}

extern std::string g_customEnvironmentsDir;
extern std::mutex g_customEnvironmentsDirMutex;
std::string ValidateEnvironmentFileMessageKey(const char* path);
int TranscodeEnvironmentTexturesToAstc(const char* modelPath);

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetCustomEnvironmentsDir(JNIEnv* env, jobject, jstring dir) {
    if (!dir) return;
    const char* dirStr = env->GetStringUTFChars(dir, nullptr);
    if (!dirStr) return;
    {
        std::lock_guard<std::mutex> lock(g_customEnvironmentsDirMutex);
        g_customEnvironmentsDir = dirStr;
    }
    env->ReleaseStringUTFChars(dir, dirStr);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeValidateEnvironmentFile(JNIEnv* env, jobject, jstring path) {
    if (!path) return env->NewStringUTF("env_error_corrupt_file");
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    if (!pathStr) return env->NewStringUTF("env_error_corrupt_file");
    const std::string key = ValidateEnvironmentFileMessageKey(pathStr);
    env->ReleaseStringUTFChars(path, pathStr);
    return env->NewStringUTF(key.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeTranscodeEnvironmentTextures(JNIEnv* env, jobject, jstring path) {
    if (!path) return 0;
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    if (!pathStr) return 0;
    const int written = TranscodeEnvironmentTexturesToAstc(pathStr);
    env->ReleaseStringUTFChars(path, pathStr);
    return written;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPauseOnExit(JNIEnv*, jobject, jboolean enabled) {
    set_pause_on_exit(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetAmbientMode(JNIEnv*, jobject, jboolean enabled) {
    set_ambient_mode_enabled(enabled ? 1 : 0);
}

// RF-ENV-007: Ajuste de Iluminação e Cor do Ambiente (Fase 0.5 §4)
static std::atomic<float> g_environmentBrightness{1.0f};
static std::atomic<float> g_screenGlowIntensity{0.85f};
static std::atomic<float> g_colorTemperature{6500.0f};
static std::atomic<float> g_hdrLuminance{color_grading::kHdrLuminanceDefault};
static std::atomic<bool> g_nightModeEnabled{false};

float get_environment_brightness() {
    return g_environmentBrightness.load(std::memory_order_relaxed);
}

float get_screen_glow_intensity() {
    return g_screenGlowIntensity.load(std::memory_order_relaxed);
}

float get_color_temperature() {
    return g_colorTemperature.load(std::memory_order_relaxed);
}

float get_hdr_luminance() {
    return g_hdrLuminance.load(std::memory_order_relaxed);
}

bool get_night_mode_enabled() {
    return g_nightModeEnabled.load(std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetEnvironmentBrightness(JNIEnv*, jobject, jfloat brightness) {
    float clamped = brightness;
    if (clamped < 0.0f) clamped = 0.0f;
    if (clamped > 1.0f) clamped = 1.0f;
    g_environmentBrightness.store(clamped, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenGlowIntensity(JNIEnv*, jobject, jfloat intensity) {
    float clamped = intensity;
    if (clamped < 0.0f) clamped = 0.0f;
    if (clamped > 1.0f) clamped = 1.0f;
    g_screenGlowIntensity.store(clamped, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetColorTemperature(JNIEnv*, jobject, jfloat kelvin) {
    float clamped = kelvin;
    if (clamped < 2700.0f) clamped = 2700.0f;
    if (clamped > 6500.0f) clamped = 6500.0f;
    g_colorTemperature.store(clamped, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetHdrLuminance(JNIEnv*, jobject, jfloat luminance) {
    g_hdrLuminance.store(std::clamp(luminance, color_grading::kHdrLuminanceMin, color_grading::kHdrLuminanceMax),
                         std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetNightMode(JNIEnv*, jobject, jboolean enabled) {
    g_nightModeEnabled.store(enabled != JNI_FALSE, std::memory_order_relaxed);
}

// Fase 0.3 Seção 5: Hand Tracking / Gestos (XR_EXT_hand_tracking)
static std::atomic<bool> g_handTrackingEnabled{true};

extern "C" bool get_hand_tracking_enabled() {
    return g_handTrackingEnabled.load(std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetHandTrackingEnabled(JNIEnv*, jobject, jboolean enabled) {
    g_handTrackingEnabled.store(enabled != JNI_FALSE, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetHandTrackingEnabled(JNIEnv*, jobject) {
    return g_handTrackingEnabled.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetUpscalingMode(JNIEnv*, jobject, jint mode) {
    set_upscaling_mode(static_cast<uint32_t>(mode < 0 ? 0 : mode));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetMatchContentFrameRate(JNIEnv*, jobject, jboolean enabled) {
    set_match_content_frame_rate(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetThermalLevel(JNIEnv*, jobject, jint level) {
    set_thermal_level(static_cast<uint32_t>(level));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDeviceTotalMemoryBytes(JNIEnv*, jobject, jlong bytes) {
    set_device_total_memory_bytes(static_cast<uint64_t>(bytes));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetVideoDecoders(JNIEnv* env, jobject, jstring list) {
    if (list == nullptr) return;
    const char* s = env->GetStringUTFChars(list, nullptr);
    if (s == nullptr) return;
    set_video_decoders(s);
    env->ReleaseStringUTFChars(list, s);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDebugStatsEnabled(JNIEnv*, jobject, jboolean enabled) {
    g_debugStatsEnabled.store(enabled, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlaySmb(JNIEnv* env, jobject,
                                            jstring host, jint port, jstring share,
                                            jstring path, jstring username,
                                            jstring password, jstring domain, jfloat startTimeSec) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* sh = env->GetStringUTFChars(share, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    start_smb_playback(h, (int32_t)port, sh, p, u, pw, d, startTimeSec);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(share, sh);
    env->ReleaseStringUTFChars(path, p);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbListShares(JNIEnv* env, jobject,
                                                   jstring host, jint port,
                                                   jstring username, jstring password,
                                                   jstring domain) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    char* result = smb_list_shares(h, (int32_t)port, u, pw, d);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbListDirectory(JNIEnv* env, jobject,
                                                      jstring host, jint port,
                                                      jstring username, jstring password,
                                                      jstring domain, jstring share,
                                                      jstring path) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    const char* sh = env->GetStringUTFChars(share, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = smb_list_directory(h, (int32_t)port, u, pw, d, sh, p);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    env->ReleaseStringUTFChars(share, sh);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

// Poda de pastas vazias (rede) — ver comentario em
// rust/bridge/src/network.rs::smb_scan_folder_has_media. Chamada BLOQUEANTE
// (pode levar ate o deadline de seguranca inteiro), Kotlin SEMPRE de
// Dispatchers.IO.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbScanFolderHasMedia(JNIEnv* env, jobject,
                                                         jstring host, jint port,
                                                         jstring username, jstring password,
                                                         jstring domain, jstring share,
                                                         jstring path, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    const char* sh = env->GetStringUTFChars(share, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = smb_scan_folder_has_media(h, (int32_t)port, u, pw, d, sh, p, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    env->ReleaseStringUTFChars(share, sh);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayFtp(JNIEnv* env, jobject,
                                            jstring host, jint port, jstring path,
                                            jstring username, jstring password, jfloat startTimeSec) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    start_ftp_playback(h, (int32_t)port, p, u, pw, startTimeSec);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(path, p);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeFtpListDirectory(JNIEnv* env, jobject,
                                                      jstring host, jint port,
                                                      jstring username, jstring password,
                                                      jstring path) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = ftp_list_directory(h, (int32_t)port, u, pw, p);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

// Poda de pastas vazias (rede) — ver comentario em
// nativeSmbScanFolderHasMedia acima.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeFtpScanFolderHasMedia(JNIEnv* env, jobject,
                                                         jstring host, jint port,
                                                         jstring username, jstring password,
                                                         jstring path, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = ftp_scan_folder_has_media(h, (int32_t)port, u, pw, p, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlaySftp(JNIEnv* env, jobject,
                                             jstring host, jint port, jstring path,
                                             jstring username, jstring password,
                                             jstring privateKey, jstring expectedFingerprint,
                                             jfloat startTimeSec) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* k = env->GetStringUTFChars(privateKey, nullptr);
    const char* fp = env->GetStringUTFChars(expectedFingerprint, nullptr);
    start_sftp_playback(h, (int32_t)port, p, u, pw, k, fp, startTimeSec);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(path, p);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(privateKey, k);
    env->ReleaseStringUTFChars(expectedFingerprint, fp);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpListDirectory(JNIEnv* env, jobject,
                                                       jstring host, jint port,
                                                       jstring username, jstring password,
                                                       jstring privateKey, jstring expectedFingerprint,
                                                       jstring path) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* k = env->GetStringUTFChars(privateKey, nullptr);
    const char* fp = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = sftp_list_directory(h, (int32_t)port, u, pw, k, fp, p);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(privateKey, k);
    env->ReleaseStringUTFChars(expectedFingerprint, fp);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

// Poda de pastas vazias (rede) — ver comentario em
// nativeSmbScanFolderHasMedia acima.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpScanFolderHasMedia(JNIEnv* env, jobject,
                                                          jstring host, jint port,
                                                          jstring username, jstring password,
                                                          jstring privateKey, jstring expectedFingerprint,
                                                          jstring path, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* k = env->GetStringUTFChars(privateKey, nullptr);
    const char* fp = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = sftp_scan_folder_has_media(h, (int32_t)port, u, pw, k, fp, p, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(privateKey, k);
    env->ReleaseStringUTFChars(expectedFingerprint, fp);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

// T6.2 / #57: Consulta host key SFTP para confirmacao TOFU sem autenticar.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpProbeHostKey(JNIEnv* env, jobject,
                                                     jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    char* result = sftp_probe_host_key(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
    return RustStringToJStringAndFree(env, result);
}

// Drops the pooled SMB/SFTP/FTP/NFS sessions of a removed server. Does not block.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSmbClosePooledSessions(JNIEnv* env, jobject,
                                                          jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    smb_close_pooled_sessions(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSftpClosePooledSessions(JNIEnv* env, jobject,
                                                           jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    sftp_close_pooled_sessions(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeFtpClosePooledSessions(JNIEnv* env, jobject,
                                                          jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    ftp_close_pooled_sessions(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeNfsClosePooledSessions(JNIEnv* env, jobject,
                                                          jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    nfs_close_pooled_sessions(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayNfs(JNIEnv* env, jobject,
                                            jstring host, jint port, jstring exportPath,
                                            jstring filePath, jint version, jfloat startTimeSec) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* ep = env->GetStringUTFChars(exportPath, nullptr);
    const char* fp = env->GetStringUTFChars(filePath, nullptr);
    start_nfs_playback(h, (int32_t)port, ep, fp, (int32_t)version, startTimeSec);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(exportPath, ep);
    env->ReleaseStringUTFChars(filePath, fp);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsListDirectory(JNIEnv* env, jobject,
                                                     jstring host, jint port,
                                                     jstring exportPath, jstring dirPath,
                                                     jint version) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* ep = env->GetStringUTFChars(exportPath, nullptr);
    const char* dp = env->GetStringUTFChars(dirPath, nullptr);
    char* result = nfs_list_directory(h, (int32_t)port, ep, dp, (int32_t)version);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(exportPath, ep);
    env->ReleaseStringUTFChars(dirPath, dp);
    return RustStringToJStringAndFree(env, result);
}

// Poda de pastas vazias (rede) — ver comentario em
// nativeSmbScanFolderHasMedia acima.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsScanFolderHasMedia(JNIEnv* env, jobject,
                                                         jstring host, jint port,
                                                         jstring exportPath, jstring dirPath,
                                                         jint version, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* ep = env->GetStringUTFChars(exportPath, nullptr);
    const char* dp = env->GetStringUTFChars(dirPath, nullptr);
    char* result = nfs_scan_folder_has_media(h, (int32_t)port, ep, dp, (int32_t)version, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(exportPath, ep);
    env->ReleaseStringUTFChars(dirPath, dp);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsListExports(JNIEnv* env, jobject,
                                                  jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    char* result = nfs_list_exports(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayWebdav(JNIEnv* env, jobject,
                                             jstring host, jint port, jstring basePath,
                                             jstring filePath, jstring username, jstring password,
                                             jboolean useHttps, jboolean acceptInvalidCerts, jfloat startTimeSec) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* bp = env->GetStringUTFChars(basePath, nullptr);
    const char* fp = env->GetStringUTFChars(filePath, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    start_webdav_playback(h, (int32_t)port, bp, fp, u, pw,
                          useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0, startTimeSec);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(basePath, bp);
    env->ReleaseStringUTFChars(filePath, fp);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeWebdavListDirectory(JNIEnv* env, jobject,
                                                      jstring host, jint port,
                                                      jstring basePath, jstring dirPath,
                                                      jstring username, jstring password,
                                                      jboolean useHttps, jboolean acceptInvalidCerts) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* bp = env->GetStringUTFChars(basePath, nullptr);
    const char* dp = env->GetStringUTFChars(dirPath, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    char* result = webdav_list_directory(h, (int32_t)port, bp, dp, u, pw,
                                        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(basePath, bp);
    env->ReleaseStringUTFChars(dirPath, dp);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    return RustStringToJStringAndFree(env, result);
}

// Poda de pastas vazias (rede) — ver comentario em
// nativeSmbScanFolderHasMedia acima.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeWebdavScanFolderHasMedia(JNIEnv* env, jobject,
                                                            jstring host, jint port,
                                                            jstring basePath, jstring dirPath,
                                                            jstring username, jstring password,
                                                            jboolean useHttps, jboolean acceptInvalidCerts, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* bp = env->GetStringUTFChars(basePath, nullptr);
    const char* dp = env->GetStringUTFChars(dirPath, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    char* result = webdav_scan_folder_has_media(h, (int32_t)port, bp, dp, u, pw,
                                        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(basePath, bp);
    env->ReleaseStringUTFChars(dirPath, dp);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDiscoveryScan(JNIEnv* env, jobject,
                                                 jint timeoutMs) {
    char* result = discovery_scan_network((uint32_t)timeoutMs);
    return RustStringToJStringAndFree(env, result);
}

// Network thumbnails: open once, then read metadata and decode from the same session.
// BLOCKING (network + decode) -- Kotlin always calls from Dispatchers.IO.
extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeSmbThumbnailOpen(JNIEnv* env, jobject,
        jstring host, jint port, jstring username, jstring password, jstring domain,
        jstring share, jstring path, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    const char* sh = env->GetStringUTFChars(share, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    uint64_t handle = smb_thumbnail_open(h, (int32_t)port, u, pw, d, sh, p, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    env->ReleaseStringUTFChars(share, sh);
    env->ReleaseStringUTFChars(path, p);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeFtpThumbnailOpen(JNIEnv* env, jobject,
        jstring host, jint port, jstring username, jstring password, jstring path,
        jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    uint64_t handle = ftp_thumbnail_open(h, (int32_t)port, u, pw, p, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(path, p);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeSftpThumbnailOpen(JNIEnv* env, jobject,
        jstring host, jint port, jstring username, jstring password, jstring privateKey,
        jstring expectedFingerprint, jstring path, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* k = env->GetStringUTFChars(privateKey, nullptr);
    const char* fp = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    uint64_t handle = sftp_thumbnail_open(h, (int32_t)port, u, pw, k, fp, p, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(privateKey, k);
    env->ReleaseStringUTFChars(expectedFingerprint, fp);
    env->ReleaseStringUTFChars(path, p);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeNfsThumbnailOpen(JNIEnv* env, jobject,
        jstring host, jint port, jstring exportPath, jstring filePath, jint version,
        jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* ep = env->GetStringUTFChars(exportPath, nullptr);
    const char* fp = env->GetStringUTFChars(filePath, nullptr);
    uint64_t handle = nfs_thumbnail_open(h, (int32_t)port, ep, fp, (int32_t)version, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(exportPath, ep);
    env->ReleaseStringUTFChars(filePath, fp);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeWebdavThumbnailOpen(JNIEnv* env, jobject,
        jstring host, jint port, jstring basePath, jstring filePath, jstring username,
        jstring password, jboolean useHttps, jboolean acceptInvalidCerts, jlong cancelToken) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* bp = env->GetStringUTFChars(basePath, nullptr);
    const char* fp = env->GetStringUTFChars(filePath, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    uint64_t handle = webdav_thumbnail_open(h, (int32_t)port, bp, fp, u, pw,
        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(basePath, bp);
    env->ReleaseStringUTFChars(filePath, fp);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    return (jlong)handle;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeThumbnailSessionMetadata(JNIEnv* env, jobject, jlong handle) {
    return RustStringToJStringAndFree(env, thumbnail_session_metadata((uint64_t)handle));
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_tucavr_VRActivity_nativeThumbnailSessionDecode(JNIEnv* env, jobject, jlong handle,
        jint maxWidth, jint maxHeight) {
    uint32_t outWidth = 0, outHeight = 0;
    size_t outLen = 0;
    uint8_t* data = thumbnail_session_decode((uint64_t)handle, (uint32_t)maxWidth, (uint32_t)maxHeight,
                                             &outWidth, &outHeight, &outLen);
    return RustThumbnailToJByteArrayAndFree(env, data, outLen);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeThumbnailSessionClose(JNIEnv*, jobject, jlong handle) {
    thumbnail_session_close((uint64_t)handle);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCancelFolderScan(JNIEnv*, jobject, jlong cancelToken) {
    cancel_folder_scan((uint64_t)cancelToken);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCancelThumbnailGeneration(JNIEnv* env, jobject, jlong cancelToken) {
    cancel_thumbnail_generation((uint64_t)cancelToken);
}

// Preview de arrasto no seekbar (T-seek-ux) — mesma logica de
// nativeSmbGenerateThumbnail, devolve N frames concatenados em vez de 1.
// outWidth/outHeight/outCount descartados de proposito: o Kotlin ja sabe
// max_width/max_height (foi ele quem pediu) e calcula count como
// byteArray.size / (width*height*4).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_tucavr_VRActivity_nativeSmbGenerateThumbnailStrip(JNIEnv* env, jobject,
                                                              jstring host, jint port,
                                                              jstring username, jstring password,
                                                              jstring domain, jstring share, jstring path,
                                                              jfloat intervalSeconds,
                                                              jint maxWidth, jint maxHeight) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    const char* sh = env->GetStringUTFChars(share, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    uint32_t outWidth = 0, outHeight = 0;
    size_t outCount = 0, outLen = 0;
    uint8_t* data = smb_generate_thumbnail_strip(h, (int32_t)port, u, pw, d, sh, p, (float)intervalSeconds,
                                                  (uint32_t)maxWidth, (uint32_t)maxHeight,
                                                  &outWidth, &outHeight, &outCount, &outLen);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    env->ReleaseStringUTFChars(share, sh);
    env->ReleaseStringUTFChars(path, p);
    return RustThumbnailStripToJByteArrayAndFree(env, data, outLen);
}

// Mesma logica de nativeSmbGenerateThumbnailStrip, para um arquivo num
// servidor SFTP.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_tucavr_VRActivity_nativeSftpGenerateThumbnailStrip(JNIEnv* env, jobject,
                                                               jstring host, jint port,
                                                               jstring username, jstring password,
                                                               jstring privateKey, jstring expectedFingerprint,
                                                               jstring path,
                                                               jfloat intervalSeconds,
                                                               jint maxWidth, jint maxHeight) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* k = env->GetStringUTFChars(privateKey, nullptr);
    const char* fp = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    uint32_t outWidth = 0, outHeight = 0;
    size_t outCount = 0, outLen = 0;
    uint8_t* data = sftp_generate_thumbnail_strip(h, (int32_t)port, u, pw, k, fp, p, (float)intervalSeconds,
                                                   (uint32_t)maxWidth, (uint32_t)maxHeight,
                                                   &outWidth, &outHeight, &outCount, &outLen);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(privateKey, k);
    env->ReleaseStringUTFChars(expectedFingerprint, fp);
    env->ReleaseStringUTFChars(path, p);
    return RustThumbnailStripToJByteArrayAndFree(env, data, outLen);
}

// Interrompe uma geracao de tira de scrub ja em andamento (chamadas acima sao
// sincronas/bloqueantes — um Job.cancel() do lado Kotlin nao as interrompe).
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCancelScrubStrip(JNIEnv* env, jobject) {
    cancel_thumbnail_strip_generation();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeProbeHttpUrl(JNIEnv* env, jobject, jstring url) {
    const char* urlStr = env->GetStringUTFChars(url, nullptr);
    char* result = probe_http_url(urlStr);
    env->ReleaseStringUTFChars(url, urlStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDlnaGetDevice(JNIEnv* env, jobject, jstring location) {
    const char* locStr = env->GetStringUTFChars(location, nullptr);
    char* result = dlna_get_device_description(locStr);
    env->ReleaseStringUTFChars(location, locStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDlnaBrowse(JNIEnv* env, jobject, jstring controlUrl,
                                              jstring objectId, jint startIndex, jint maxCount) {
    const char* ctrlStr = env->GetStringUTFChars(controlUrl, nullptr);
    const char* objStr = env->GetStringUTFChars(objectId, nullptr);

    char* result = dlna_browse_directory(ctrlStr, objStr, (uint32_t)startIndex, (uint32_t)maxCount);

    env->ReleaseStringUTFChars(controlUrl, ctrlStr);
    env->ReleaseStringUTFChars(objectId, objStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeHlsProbeVariants(JNIEnv* env, jobject, jstring url) {
    const char* urlStr = env->GetStringUTFChars(url, nullptr);
    char* result = hls_probe_variants(urlStr);
    env->ReleaseStringUTFChars(url, urlStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDashProbeRepresentations(JNIEnv* env, jobject, jstring url) {
    const char* urlStr = env->GetStringUTFChars(url, nullptr);
    char* result = dash_probe_representations(urlStr);
    env->ReleaseStringUTFChars(url, urlStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeReadMediaMetadata(JNIEnv* env, jobject, jstring path) {
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = read_media_metadata(p);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbReadMetadata(JNIEnv* env, jobject,
                                                    jstring host, jint port,
                                                    jstring username, jstring password,
                                                    jstring domain, jstring share,
                                                    jstring path) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* d = env->GetStringUTFChars(domain, nullptr);
    const char* sh = env->GetStringUTFChars(share, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = smb_read_metadata(h, (int32_t)port, u, pw, d, sh, p);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(domain, d);
    env->ReleaseStringUTFChars(share, sh);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeFtpReadMetadata(JNIEnv* env, jobject,
                                                    jstring host, jint port,
                                                    jstring username, jstring password,
                                                    jstring path) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = ftp_read_metadata(h, (int32_t)port, u, pw, p);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpReadMetadata(JNIEnv* env, jobject,
                                                     jstring host, jint port,
                                                     jstring username, jstring password,
                                                     jstring privateKey, jstring expectedFingerprint,
                                                     jstring path) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    const char* k = env->GetStringUTFChars(privateKey, nullptr);
    const char* fp = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* p = env->GetStringUTFChars(path, nullptr);
    char* result = sftp_read_metadata(h, (int32_t)port, u, pw, k, fp, p);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    env->ReleaseStringUTFChars(privateKey, k);
    env->ReleaseStringUTFChars(expectedFingerprint, fp);
    env->ReleaseStringUTFChars(path, p);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsReadMetadata(JNIEnv* env, jobject,
                                                    jstring host, jint port,
                                                    jstring exportPath, jstring filePath,
                                                    jint version) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* ep = env->GetStringUTFChars(exportPath, nullptr);
    const char* fp = env->GetStringUTFChars(filePath, nullptr);
    char* result = nfs_read_metadata(h, (int32_t)port, ep, fp, (int32_t)version);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(exportPath, ep);
    env->ReleaseStringUTFChars(filePath, fp);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeWebdavReadMetadata(JNIEnv* env, jobject,
                                                       jstring host, jint port,
                                                       jstring basePath, jstring filePath,
                                                       jstring username, jstring password,
                                                       jboolean useHttps, jboolean acceptInvalidCerts) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    const char* bp = env->GetStringUTFChars(basePath, nullptr);
    const char* fp = env->GetStringUTFChars(filePath, nullptr);
    const char* u = env->GetStringUTFChars(username, nullptr);
    const char* pw = env->GetStringUTFChars(password, nullptr);
    char* result = webdav_read_metadata(h, (int32_t)port, bp, fp, u, pw,
                                        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0);
    env->ReleaseStringUTFChars(host, h);
    env->ReleaseStringUTFChars(basePath, bp);
    env->ReleaseStringUTFChars(filePath, fp);
    env->ReleaseStringUTFChars(username, u);
    env->ReleaseStringUTFChars(password, pw);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetAudioTrack(JNIEnv* env, jobject, jint ordinal) {
    set_desired_audio_track((uint32_t)(ordinal < 0 ? 0 : ordinal));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSpatialAudioMode(JNIEnv* env, jobject, jint mode) {
    set_spatial_audio_mode((uint32_t)(mode < 0 ? 0 : mode));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSpatialAudioHeadTracking(JNIEnv* env, jobject, jboolean enabled) {
    set_spatial_audio_head_tracking(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetAudioScreenLocked(JNIEnv* env, jobject, jboolean locked) {
    set_audio_screen_locked(locked ? 1 : 0);
}

// ============================================================================
// Métodos JNI de Legendas (SRT / WebVTT — Fase 0.2 T9.1-T9.6)
// ============================================================================

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSubtitleTrack(JNIEnv* env, jobject, jint trackIndex) {
    set_subtitle_track((int32_t)trackIndex);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeUpdateTextSubtitleBitmap(
    JNIEnv* env, jobject, jlong seq, jbyteArray rgba, jint width, jint height) {
    if (!rgba || width <= 0 || height <= 0) return;
    const uint64_t seqU64 = static_cast<uint64_t>(seq);
    if (seqU64 != g_textSubtitleSeq.load(std::memory_order_acquire)) {
        return;
    }
    const jsize len = env->GetArrayLength(rgba);
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    if (len < 0 || static_cast<size_t>(len) < expected) return;
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    env->GetByteArrayRegion(rgba, 0, len, reinterpret_cast<jbyte*>(buf.data()));
    {
        std::lock_guard<std::mutex> lock(g_textSubtitleMutex);
        g_textSubtitleRgba = std::move(buf);
        g_textSubtitleWidth = static_cast<uint32_t>(width);
        g_textSubtitleHeight = static_cast<uint32_t>(height);
        g_textSubtitleReadySeq = seqU64;
    }
    g_textSubtitleDirty.store(true, std::memory_order_release);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGetSubtitleTrack(JNIEnv* env, jobject) {
    return (jint)get_subtitle_track();
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSubtitleOffsetMs(JNIEnv* env, jobject, jlong offsetMs) {
    set_subtitle_offset_ms((int64_t)offsetMs);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeGetSubtitleOffsetMs(JNIEnv* env, jobject) {
    return (jlong)get_subtitle_offset_ms();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeLoadExternalSubtitle(JNIEnv* env, jobject, jstring path) {
    if (!path) return JNI_FALSE;
    const char* p = env->GetStringUTFChars(path, nullptr);
    uint32_t count = load_external_subtitle(p);
    env->ReleaseStringUTFChars(path, p);
    return count > 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGetSubtitleTrackCount(JNIEnv* env, jobject) {
    return (jint)get_subtitle_track_count();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeGetSubtitleTrackInfoWire(JNIEnv* env, jobject) {
    char* result = get_subtitle_track_info_wire();
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeGetAudioTrackInfoWire(JNIEnv* env, jobject) {
    char* result = get_audio_track_info_wire();
    return RustStringToJStringAndFree(env, result);
}

// T7.6: idioma do sistema (BCP-47, ex.: "pt-BR") para auto-seleção de faixa
// de legenda embutida no próximo load.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPreferredSubtitleLanguage(JNIEnv* env, jobject, jstring lang) {
    if (!lang) {
        set_preferred_subtitle_language("");
        return;
    }
    const char* l = env->GetStringUTFChars(lang, nullptr);
    set_preferred_subtitle_language(l ? l : "");
    if (l) env->ReleaseStringUTFChars(lang, l);
}

// =============================================================================
// JNI: com.tucavr.download.DownloadBridge (Fase 0.4 Seção 4)
// =============================================================================

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_download_DownloadBridge_nativeEnqueue(JNIEnv* env, jobject, jstring jId, jstring jUri, jstring jDest) {
    if (!jId || !jUri || !jDest) return -1;
    const char* idStr = env->GetStringUTFChars(jId, nullptr);
    const char* uriStr = env->GetStringUTFChars(jUri, nullptr);
    const char* destStr = env->GetStringUTFChars(jDest, nullptr);

    int32_t ret = download_enqueue(idStr, uriStr, destStr);

    env->ReleaseStringUTFChars(jId, idStr);
    env->ReleaseStringUTFChars(jUri, uriStr);
    env->ReleaseStringUTFChars(jDest, destStr);
    return ret;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_download_DownloadBridge_nativePause(JNIEnv* env, jobject, jstring jId) {
    if (!jId) return -1;
    const char* idStr = env->GetStringUTFChars(jId, nullptr);
    int32_t ret = download_pause(idStr);
    env->ReleaseStringUTFChars(jId, idStr);
    return ret;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_download_DownloadBridge_nativeResume(JNIEnv* env, jobject, jstring jId) {
    if (!jId) return -1;
    const char* idStr = env->GetStringUTFChars(jId, nullptr);
    int32_t ret = download_resume(idStr);
    env->ReleaseStringUTFChars(jId, idStr);
    return ret;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_download_DownloadBridge_nativeCancel(JNIEnv* env, jobject, jstring jId) {
    if (!jId) return -1;
    const char* idStr = env->GetStringUTFChars(jId, nullptr);
    int32_t ret = download_cancel(idStr);
    env->ReleaseStringUTFChars(jId, idStr);
    return ret;
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_com_tucavr_download_DownloadBridge_nativeGetStats(JNIEnv* env, jobject, jstring jId) {
    if (!jId) return nullptr;
    const char* idStr = env->GetStringUTFChars(jId, nullptr);

    uint64_t downloaded = 0;
    uint64_t total = 0;
    uint64_t speed = 0;
    uint32_t state = 0;

    int32_t ret = download_get_stats(idStr, &downloaded, &total, &speed, &state);
    env->ReleaseStringUTFChars(jId, idStr);

    if (ret != 0) return nullptr;

    jlongArray array = env->NewLongArray(4);
    if (!array) return nullptr;

    jlong values[4] = { (jlong)downloaded, (jlong)total, (jlong)speed, (jlong)state };
    env->SetLongArrayRegion(array, 0, 4, values);
    return array;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_download_DownloadBridge_nativeSetPlaybackActive(JNIEnv*, jobject, jboolean active) {
    download_set_playback_active(active ? 1 : 0);
}
