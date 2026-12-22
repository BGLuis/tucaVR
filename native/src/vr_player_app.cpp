#include <openxr/openxr.h>
#include "XrApp.h"
#include "OVR_Math.h"
#include "Render/GlGeometry.h"
#include "Render/SurfaceRender.h"
#include "Render/GlProgram.h"
#include "Render/GlTexture.h"
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3ext.h>
#include <android/log.h>
#include "Render/BeamRenderer.h"
#include "vr_player_feedback_overlay.h"
#include <media/NdkImageReader.h>
#include <media/NdkImage.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>
#include <atomic>
#include <mutex>
#include <string>
#include "debug_stats.h"
#include "screen_mode.h"
#include "dominant_hand.h"

static char g_sessionId[32] = "--------";
static std::mutex g_sessionIdMutex;

static inline void get_current_session_id(char* out, size_t maxLen) {
    std::lock_guard<std::mutex> lock(g_sessionIdMutex);
    snprintf(out, maxLen, "%s", g_sessionId);
}

#define LOGI(fmt, ...) do { \
    char _sId[32]; \
    get_current_session_id(_sId, sizeof(_sId)); \
    __android_log_print(ANDROID_LOG_INFO, "VRPlayerApp", "[s:%s] " fmt, _sId, ##__VA_ARGS__); \
} while (0)

#define LOGW(fmt, ...) do { \
    char _sId[32]; \
    get_current_session_id(_sId, sizeof(_sId)); \
    __android_log_print(ANDROID_LOG_WARN, "VRPlayerApp", "[s:%s] " fmt, _sId, ##__VA_ARGS__); \
} while (0)

#define LOGE(fmt, ...) do { \
    char _sId[32]; \
    get_current_session_id(_sId, sizeof(_sId)); \
    __android_log_print(ANDROID_LOG_ERROR, "VRPlayerApp", "[s:%s] " fmt, _sId, ##__VA_ARGS__); \
} while (0)

extern "C" {
    extern void set_session_id(const char* session_id);
    extern void start_video_playback(const char* path, float startTimeSec);
    extern void stop_video_playback();
    extern void toggle_play_pause();
    extern void on_app_focus_lost();
    extern void on_app_focus_gained();
    extern AHardwareBuffer* get_current_video_frame();
    extern void get_video_progress(float* current, float* total);
    extern uint64_t get_video_frames_decoded_count(); // debug, ver docs/DEBUGGING.md
    // Instrumentacao adicional (docs/NETWORK-IO-PERFORMANCE.md) — ver
    // comentario no bloco equivalente de vr_player_app_vulkan.cpp.
    extern uint64_t get_video_frames_output_count();
    extern uint64_t get_video_frames_dropped_count();
    extern uint32_t get_video_queue_depth();
    extern uint64_t get_network_bytes_read();
    // Diagnostico do gargalo de throughput (docs/NETWORK-IO-PERFORMANCE.md
    // secao 7) — ver comentario equivalente em vr_player_app_vulkan.cpp.
    extern float get_network_last_block_fetch_ms();
    extern uint64_t get_network_blocks_fetched();
    extern uint64_t get_network_blocks_discarded();
    extern uint32_t get_last_seek_latency_ms(); // debug, ver docs/DEBUGGING.md
    extern void set_video_volume(float volume);
    extern float get_video_volume();
    extern void set_playback_speed(float speed);
    extern float get_playback_speed();
    extern void cycle_audio_track();
    extern void seek_video_playback(float position);
    // UX de feedback (loading/play-pause) — ver comentario em
    // rust/bridge/src/lib.rs sobre spawn_loading/LOADING_COUNT. Nao toca o
    // mutex de CONTROLLER, seguro de chamar no mesmo poll ~10Hz abaixo.
    extern uint32_t get_playback_is_loading();
    extern uint32_t get_playback_is_playing();
    // Overlay de feedback sobre a tela de video (ver vr_player_feedback_overlay.h):
    // sequencia nos 32 bits altos, FeedbackKind nos 32 baixos.
    extern uint64_t get_playback_feedback_event();

    // T6/T7: SMB e HTTP(S) — ver rust/bridge/src/network.rs. Playback de URL
    // HTTP(S) reusa start_video_playback (o Demuxer despacha por esquema);
    // so SMB precisa de uma entrada dedicada, porque as credenciais vem
    // como parametros separados em vez de uma URI unica (nunca cruza o JNI
    // uma string "smb://user:pass@host/..." — ver nota em bridge/src/network.rs).
    extern void start_smb_playback(const char* host, int32_t port, const char* share,
                                    const char* path, const char* username,
                                    const char* password, const char* domain, float startTimeSec);
    extern char* smb_list_shares(const char* host, int32_t port, const char* username,
                                  const char* password, const char* domain);
    extern char* smb_list_directory(const char* host, int32_t port, const char* username,
                                     const char* password, const char* domain,
                                     const char* share, const char* path);
    extern char* probe_http_url(const char* url);
    extern void free_rust_string(char* ptr);
    extern char* take_last_playback_error();
    extern void request_audio_reopen();

    // T6.4: FTP — mesmo padrao de start_smb_playback/smb_list_directory
    // (credenciais como parametros separados, nunca uma URI unica cruzando
    // o JNI). Ver rust/bridge/src/network.rs.
    extern void start_ftp_playback(const char* host, int32_t port, const char* path,
                                    const char* username, const char* password, float startTimeSec);
    extern char* ftp_list_directory(const char* host, int32_t port, const char* username,
                                     const char* password, const char* path);

    // T6.4: SFTP — mesmo padrao, com `private_key` (conteudo PEM, nao um
    // caminho de arquivo — ver rust/protocols/src/sftp/uri.rs) a mais.
    extern void start_sftp_playback(const char* host, int32_t port, const char* path,
                                     const char* username, const char* password,
                                     const char* private_key, const char* expected_fingerprint,
                                     float startTimeSec);
    extern char* sftp_list_directory(const char* host, int32_t port, const char* username,
                                      const char* password, const char* private_key,
                                      const char* expected_fingerprint, const char* path);
    extern char* sftp_probe_host_key(const char* host, int32_t port);

    extern void smb_close_pooled_sessions(const char* host, int32_t port);
    extern void sftp_close_pooled_sessions(const char* host, int32_t port);

    // T5.1/T5.2/T5.4: NFS
    extern void start_nfs_playback(const char* host, int32_t port, const char* export_path,
                                    const char* file_path, int32_t version, float startTimeSec);
    extern char* nfs_list_directory(const char* host, int32_t port, const char* export_path,
                                     const char* dir_path, int32_t version);
    extern char* nfs_list_exports(const char* host, int32_t port);

    // WebDAV
    extern void start_webdav_playback(const char* host, int32_t port, const char* base_path,
                                      const char* file_path, const char* username,
                                      const char* password, int32_t use_https,
                                      int32_t accept_invalid_certs, float startTimeSec);
    extern char* webdav_list_directory(const char* host, int32_t port, const char* base_path,
                                       const char* dir_path, const char* username,
                                       const char* password, int32_t use_https,
                                       int32_t accept_invalid_certs);

    // T10.1: Descoberta Automática
    extern char* discovery_scan_network(uint32_t timeout_ms);

    // T7.2/T7.3: DLNA
    extern char* dlna_get_device_description(const char* location);
    extern char* dlna_browse_directory(const char* control_url, const char* object_id, uint32_t start_index, uint32_t max_count);

    // T8.1/T8.6: HLS
    extern char* hls_probe_variants(const char* url);
    // T2.1/T2.6: DASH
    extern char* dash_probe_representations(const char* url);

    // Download Offline (Fase 0.4 Seção 4)
    extern int32_t download_enqueue(const char* id, const char* source_uri, const char* destination_path);
    extern int32_t download_pause(const char* id);
    extern int32_t download_resume(const char* id);
    extern int32_t download_cancel(const char* id);
    extern int32_t download_get_stats(const char* id, uint64_t* out_downloaded, uint64_t* out_total, uint64_t* out_speed_bps, uint32_t* out_state);
    extern void download_set_playback_active(uint32_t active);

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
    extern void free_rust_thumbnail_buffer(uint8_t* ptr, size_t len);

    // Preview de arrasto no seekbar (T-seek-ux): trilha de thumbnails (N
    // frames concatenados de max_width*max_height*4 bytes cada) em vez de
    // um so — ver core::thumbnail::generate_strip em rust/bridge/src/thumbnails.rs.
    // So SMB e SFTP (os dois protocolos com geracao de thumbnail hoje E
    // conexao reaproveitavel entre seeks, ver ConnectionCache em
    // rust/core/src/demuxer.rs); FTP/HTTPS nao tem thumbnail (nem strip)
    // ainda.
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

    // T1.4/T1.5/T2: modo de exibicao 3D (2D/SBS/OU/360/180) e swap-eyes —
    // estado de apresentacao puro, vive como atomics no bridge Rust (ver
    // rust/bridge/src/lib.rs para a codificacao numerica exata, que
    // `enum class ScreenMode` abaixo espelha 1:1).
    extern uint32_t cycle_3d_mode();
    extern uint32_t get_3d_mode();
    extern void set_3d_mode(uint32_t mode);
    extern void set_screen_mode_override(int32_t mode);
    extern uint32_t toggle_swap_eyes();
    extern uint32_t get_swap_eyes();
    extern uint32_t toggle_mono_view();
    extern uint32_t get_mono_view();
    extern uint32_t consume_initial_orientation(float* yaw, float* pitch, float* roll);

    // Bug de auto-hide durante digitacao no teclado nativo — ver comentario
    // completo em rust/bridge/src/lib.rs junto de KEYBOARD_ACTIVE.
    extern void set_keyboard_active(uint32_t active);
    extern uint32_t get_keyboard_active();

    // Fase 0.4 T5: Foveated Rendering. So tem efeito real no caminho Vulkan
    // (vr_player_jni_vulkan.cpp) — OVRFW::XrApp (usado neste caminho GLES)
    // nao expoe o XrSwapchain necessario pra xrUpdateSwapchainFB. O valor e
    // aceito e guardado no Rust mesmo assim (nao rejeita a chamada), so nao
    // ha nada aqui que o leia.
    extern void set_foveation_enabled(uint32_t enabled);
    extern void set_foveation_mode(uint32_t mode);
    extern uint32_t get_foveation_mode();
    // Fase 0.3 Seção 2: Passthrough / Mixed Reality. Feature Vulkan-only
    // (ver vr_player_app_vulkan.cpp: SetupPassthrough). Aqui no caminho GLES
    // os wrappers JNI existem só pra o símbolo não faltar se alguém compilar
    // -PvrplayerGraphicsApi=GLES; get_passthrough_supported() sempre retorna
    // 0 (nada neste caminho escreve o flag), então o botão da UI permanece
    // desabilitado, que é o comportamento correto.
    extern void set_passthrough_enabled(uint32_t enabled);
    extern uint32_t get_passthrough_supported();
    extern void set_passthrough_opacity(float opacity);
    extern float get_passthrough_opacity();
    extern void set_passthrough_edge_rendering(uint32_t enabled);
    extern uint32_t get_passthrough_edge_rendering();
    extern void set_chroma_key_enabled(uint32_t enabled);
    extern uint32_t get_chroma_key_enabled();
    extern void set_chroma_key_color(uint32_t color);
    extern uint32_t get_chroma_key_color();
    extern void set_chroma_key_similarity(float sim);
    extern float get_chroma_key_similarity();
    extern void set_chroma_key_smoothness(float smooth);
    extern float get_chroma_key_smoothness();
    extern void set_pause_on_exit(uint32_t enabled);
    // Fase 0.2 T14: Monitoramento Térmico (RNF-PERF-006).
    extern void set_thermal_level(uint32_t level);
    extern uint32_t get_thermal_level();

    // T13.1: metadados de midia (container/duracao/bitrate/trilhas) pra tela
    // de detalhe do arquivo — ver rust/media_logic/src/metadata_wire.rs pra
    // gramatica da string retornada. BLOQUEANTE (probe de container), mesmo
    // contrato de erro/liberacao de smb_list_directory (free_rust_string).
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
    // T13.2: seleciona a trilha de audio pro PROXIMO load_at() — chamar
    // sempre antes de tocar (inclusive ordinal 0), ver rust/bridge/src/playback_control.rs.
    extern void set_desired_audio_track(uint32_t ordinal);

    // Rastreamento de cabeça e configuração de áudio espacial
    extern void set_head_pose_orientation(float x, float y, float z, float w);
    extern void set_spatial_audio_mode(uint32_t mode);
    extern uint32_t get_spatial_audio_mode();
    extern void set_spatial_audio_head_tracking(uint32_t enabled);
    extern uint32_t get_spatial_audio_head_tracking();
    // T4.4: Screen-locked audio — speakers fixos relativos à tela
    extern void set_audio_screen_locked(uint32_t locked);
    extern uint32_t get_audio_screen_locked();
    extern void set_screen_orientation(float x, float y, float z, float w);

    // Debug Stats Modal (ver docs/DEBUGGING.md)
    extern float get_last_av_drift_ms();
    extern uint32_t get_foveation_enabled();
    extern uint32_t get_audio_track_count();
    extern uint32_t get_audio_track_index();
    extern int32_t get_subtitle_track();
    extern int64_t get_subtitle_offset_ms();
    extern void set_network_connect_timeout_secs(uint32_t secs);
}

// Debug: dump do olho esquerdo pra PPM sob demanda (ver nativeRequestFrameCapture)
// — screencap/screenrecord nao capturam vr_only (compositor OpenXR, sem layer 2D).
static std::atomic<bool> g_captureRequested{false};
static std::string g_capturePath;
static std::mutex g_capturePathMutex;

// Preview de arrasto no seekbar renderizado direto sobre o quad do video (T-seek-ux):
// Kotlin empurra bytes RGBA crus aqui (thread do painel de UI), o loop de render em
// VRPlayerApp::Render() consome no proprio frame e faz o upload GL (so a thread dona
// do contexto GL pode tocar GL). Mesmo padrao de g_captureRequested acima.
static std::atomic<bool> g_scrubOverlayDirty{false};
static std::atomic<bool> g_scrubOverlayVisible{false};
static std::vector<uint8_t> g_scrubOverlayRgba;
static uint32_t g_scrubOverlayWidth = 0;
static uint32_t g_scrubOverlayHeight = 0;
static std::mutex g_scrubOverlayMutex;

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeUpdateScrubOverlay(JNIEnv* env, jobject thiz, jbyteArray rgba, jint width, jint height) {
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
Java_com_tucavr_VRActivity_nativeSetScrubOverlayVisible(JNIEnv* env, jobject thiz, jboolean visible) {
    g_scrubOverlayVisible = (visible == JNI_TRUE);
    LOGI("nativeSetScrubOverlayVisible: %d", (int)(visible == JNI_TRUE));
}

// Fase 0.3 Seção 8: Fotos 360° e 3D estéreo (stubs para GLES)
extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeLoadPhotoBitmap(JNIEnv*, jobject, jobject, jint) { return JNI_FALSE; }

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeClearPhoto(JNIEnv*, jobject) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPhotoZoom(JNIEnv*, jobject, jfloat) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPhotoPan(JNIEnv*, jobject, jfloat, jfloat) {}

// Solicitação explícita para acordar e manter o painel de UI visível (reset de m_uiIdleTime),
// por exemplo ao abrir modais como o seletor de formato de tela (T3.4).
static std::atomic<bool> g_requestUiPanelVisible{false};
static std::atomic<bool> g_requestUiPanelHidden{false};
static std::atomic<bool> g_requestControlsPanelVisible{false};
static std::atomic<bool> g_newVideoSessionRequested{false};
static std::atomic<bool> g_stopVideoRequested{false};
static std::atomic<bool> g_modalPanelActive{false};
static std::atomic<bool> g_modalPanelShowRequested{false};
static std::atomic<bool> g_modalPanelHideRequested{false};
static std::atomic<int32_t> g_dominantHandMode{0};

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeStopVideo(JNIEnv* env, jobject thiz) {
    stop_video_playback();
    g_stopVideoRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestUiPanelVisible(JNIEnv* env, jobject thiz) {
    g_requestUiPanelVisible.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestUiPanelHidden(JNIEnv* env, jobject thiz) {
    g_requestUiPanelHidden.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestControlsPanelVisible(JNIEnv* env, jobject thiz) {
    g_requestControlsPanelVisible.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeShowModalPanel(JNIEnv* env, jobject thiz) {
    g_modalPanelShowRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeHideModalPanel(JNIEnv* env, jobject thiz) {
    g_modalPanelHideRequested.store(true);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeIsModalActive(JNIEnv* env, jobject thiz) {
    return g_modalPanelActive.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetModalDocked(JNIEnv*, jobject, jboolean, jfloat) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFullStatsActive(JNIEnv*, jobject, jboolean) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetUiPanelGeometry(JNIEnv*, jobject, jfloat, jfloat) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetByButtonAsBack(JNIEnv*, jobject, jboolean) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetHoverHapticsEnabled(JNIEnv*, jobject, jboolean) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDirectVideoLayerEnabled(JNIEnv*, jobject, jboolean) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetIntroActive(JNIEnv*, jobject, jboolean) {}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestFrameCapture(JNIEnv* env, jobject thiz, jstring path) {
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    {
        std::lock_guard<std::mutex> lock(g_capturePathMutex);
        g_capturePath = pathStr;
    }
    env->ReleaseStringUTFChars(path, pathStr);
    g_captureRequested = true;
}

// Helper comum as 3 funcoes JNI que retornam string alocada pelo Rust
// (smb_list_shares/smb_list_directory/probe_http_url): converte para
// jstring e libera o buffer original do lado Rust antes de retornar.
static jstring RustStringToJStringAndFree(JNIEnv* env, char* rustStr) {
    if (!rustStr) {
        return env->NewStringUTF("ERROR:null");
    }
    jstring result = env->NewStringUTF(rustStr);
    free_rust_string(rustStr);
    return result;
}

// Helper comum as 3 funcoes JNI de thumbnail de rede: converte o buffer RGBA
// alocado pelo Rust para jbyteArray e libera o original. Retorna nullptr
// (equivalente a Kotlin `null`) quando a geracao falhou do lado Rust.
static jbyteArray RustThumbnailToJByteArrayAndFree(JNIEnv* env, uint8_t* data, size_t len) {
    if (!data) {
        return nullptr;
    }
    jbyteArray result = env->NewByteArray((jsize)len);
    env->SetByteArrayRegion(result, 0, (jsize)len, reinterpret_cast<jbyte*>(data));
    free_rust_thumbnail_buffer(data, len);
    return result;
}

// Mesma logica de RustThumbnailToJByteArrayAndFree, pro alocador da trilha
// de thumbnails (buffer maior, free_rust_thumbnail_strip em vez de
// free_rust_thumbnail_buffer — os dois lados do Rust usam Vec::from_raw_parts
// com capacidades diferentes, nao dá pra misturar).
static jbyteArray RustThumbnailStripToJByteArrayAndFree(JNIEnv* env, uint8_t* data, size_t len) {
    if (!data) {
        return nullptr;
    }
    jbyteArray result = env->NewByteArray((jsize)len);
    env->SetByteArrayRegion(result, 0, (jsize)len, reinterpret_cast<jbyte*>(data));
    free_rust_thumbnail_strip(data, len);
    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSessionId(JNIEnv* env, jobject thiz, jstring jSessionId) {
    if (jSessionId) {
        const char* s = env->GetStringUTFChars(jSessionId, nullptr);
        {
            std::lock_guard<std::mutex> lock(g_sessionIdMutex);
            snprintf(g_sessionId, sizeof(g_sessionId), "%s", (s && s[0] != '\0') ? s : "--------");
        }
        set_session_id(s);
        env->ReleaseStringUTFChars(jSessionId, s);
    } else {
        {
            std::lock_guard<std::mutex> lock(g_sessionIdMutex);
            snprintf(g_sessionId, sizeof(g_sessionId), "--------");
        }
        set_session_id("");
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayVideo(JNIEnv* env, jobject thiz, jstring path, jfloat startTimeSec) {
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    start_video_playback(pathStr, startTimeSec);
    env->ReleaseStringUTFChars(path, pathStr);
    g_requestControlsPanelVisible.store(true);
    g_newVideoSessionRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeTogglePlayPause(JNIEnv* env, jobject thiz) {
    toggle_play_pause();
    g_requestControlsPanelVisible.store(true);
}

// Kotlin faz polling disto (ver autoPlayHandler em VRActivity.kt) pra mostrar um Toast quando
// controller.load() falha (ex.: codec nao suportado) — antes o erro so ia pro logcat.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeTakeLastPlaybackError(JNIEnv* env, jobject thiz) {
    char* rustStr = take_last_playback_error();
    if (!rustStr) {
        return nullptr;
    }
    jstring result = env->NewStringUTF(rustStr);
    free_rust_string(rustStr);
    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeRequestAudioReopen(JNIEnv* env, jobject thiz) {
    request_audio_reopen();
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSeekVideo(JNIEnv* env, jobject thiz, jfloat positionSeconds) {
    seek_video_playback(positionSeconds);
    g_requestControlsPanelVisible.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetVolume(JNIEnv* env, jobject thiz, jfloat volume) {
    set_video_volume(volume);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSpeed(JNIEnv* env, jobject thiz, jfloat speed) {
    set_playback_speed(speed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCycleAudioTrack(JNIEnv* env, jobject thiz) {
    cycle_audio_track();
}

// T1.4: botao "🧊" do painel de controles — avanca o ciclo de modo 3D e
// retorna o novo valor (0..6, ver ScreenMode/rust/bridge/src/lib.rs) pra o
// Kotlin atualizar o texto do botao sem precisar de uma segunda chamada.
extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeCycle3DMode(JNIEnv* env, jobject thiz) {
    return (jint)cycle_3d_mode();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGet3DMode(JNIEnv* env, jobject thiz) {
    return (jint)get_3d_mode();
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenMode(JNIEnv* env, jobject thiz, jint mode) {
    set_3d_mode((uint32_t)mode);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenModeOverride(JNIEnv* env, jobject thiz, jint mode) {
    set_screen_mode_override((int32_t)mode);
}

// T1.5: botao "👁 Swap eyes" — inverte qual metade do frame SBS/OU (flat ou
// esferico) vai pro olho esquerdo/direito (ver uSwapEyes nos shaders,
// SessionInit()).
extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeToggleSwapEyes(JNIEnv* env, jobject thiz) {
    return (jint)toggle_swap_eyes();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetSwapEyes(JNIEnv* env, jobject thiz) {
    return (jboolean)(get_swap_eyes() != 0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeToggleMonoView(JNIEnv* env, jobject thiz) {
    return (jboolean)(toggle_mono_view() != 0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetMonoView(JNIEnv* env, jobject thiz) {
    return (jboolean)(get_mono_view() != 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFisheyeFov(JNIEnv* env, jobject thiz, jint fov) {
    // No-op in frozen GLES fallback backend
}

// Bug de auto-hide durante digitacao — ver KEYBOARD_ACTIVE em
// rust/bridge/src/lib.rs. Chamado por VRActivity.showNativeKeyboardFor/
// hideNativeKeyboard exatamente quando o teclado nativo abre/fecha.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetKeyboardActive(JNIEnv* env, jobject thiz, jboolean active) {
    set_keyboard_active(active ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFoveationEnabled(JNIEnv* env, jobject thiz, jboolean enabled) {
    set_foveation_enabled(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetFoveationMode(JNIEnv* env, jobject thiz, jint mode) {
    set_foveation_mode(static_cast<uint32_t>(mode));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_tucavr_VRActivity_nativeGetFoveationMode(JNIEnv* env, jobject thiz) {
    return static_cast<jint>(get_foveation_mode());
}

// Fase 0.3 Seção 5: Hand Tracking / Gestos (no-op no caminho GLES congelado)
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetHandTrackingEnabled(JNIEnv*, jobject, jboolean) {}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetHandTrackingEnabled(JNIEnv*, jobject) {
    return JNI_FALSE;
}

// Fase 0.3 Seção 2: Passthrough / Mixed Reality (no-op efetivo no caminho GLES,
// ver comentário no bloco extern acima).
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPassthroughEnabled(JNIEnv* env, jobject thiz, jboolean enabled) {
    set_passthrough_enabled(enabled ? 1 : 0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeIsPassthroughSupported(JNIEnv* env, jobject thiz) {
    return get_passthrough_supported() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPassthroughStyle(JNIEnv* env, jobject thiz, jfloat opacity, jboolean edgeRendering) {
    set_passthrough_opacity(static_cast<float>(opacity));
    set_passthrough_edge_rendering(edgeRendering ? 1 : 0);
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_tucavr_VRActivity_nativeGetPassthroughOpacity(JNIEnv* env, jobject thiz) {
    return static_cast<jfloat>(get_passthrough_opacity());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetPassthroughEdgeRendering(JNIEnv* env, jobject thiz) {
    return get_passthrough_edge_rendering() ? JNI_TRUE : JNI_FALSE;
}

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
Java_com_tucavr_VRActivity_nativeResetScreenPosition(JNIEnv* env, jobject thiz) {
    // No-op em GLES
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetBedMode(JNIEnv* env, jobject thiz, jboolean enabled) {
    // No-op em GLES
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_tucavr_VRActivity_nativeGetBedMode(JNIEnv* env, jobject thiz) {
    return JNI_FALSE;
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
Java_com_tucavr_VRActivity_nativeRecenter(JNIEnv* env, jobject thiz) {
    // No-op em GLES
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenTransform(
    JNIEnv* env, jobject thiz, jfloat posX, jfloat posY, jfloat posZ, jfloat scaleX, jfloat scaleY) {
    // No-op em GLES
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetScreenCurvature(JNIEnv* env, jobject thiz, jfloat curvature) {
    // No-op em GLES
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_tucavr_VRActivity_nativeGetScreenCurvature(JNIEnv* env, jobject thiz) {
    return 0.0f;
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetEnvironment(
    JNIEnv* env, jobject thiz, jstring environmentId) {
    // No-op em GLES
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetPauseOnExit(JNIEnv* env, jobject thiz, jboolean enabled) {
    set_pause_on_exit(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetThermalLevel(JNIEnv* env, jobject thiz, jint level) {
    set_thermal_level(static_cast<uint32_t>(level));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSpatialAudioMode(JNIEnv* env, jobject thiz, jint mode) {
    set_spatial_audio_mode((uint32_t)(mode < 0 ? 0 : mode));
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetSpatialAudioHeadTracking(JNIEnv* env, jobject thiz, jboolean enabled) {
    set_spatial_audio_head_tracking(enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetAudioScreenLocked(JNIEnv* env, jobject thiz, jboolean locked) {
    set_audio_screen_locked(locked ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetDebugStatsEnabled(JNIEnv* env, jobject thiz, jboolean enabled) {
    g_debugStatsEnabled.store(enabled, std::memory_order_relaxed);
}

// T6.4: inicia playback SMB. Ver nota acima de start_smb_playback sobre por
// que as credenciais vao como parametros separados, nao uma URI.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlaySmb(JNIEnv* env, jobject thiz, jstring host, jint port,
                                            jstring share, jstring path, jstring username,
                                            jstring password, jstring domain, jfloat startTimeSec) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* shareStr = env->GetStringUTFChars(share, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* domainStr = env->GetStringUTFChars(domain, nullptr);

    start_smb_playback(hostStr, (int32_t)port, shareStr, pathStr, userStr, passStr, domainStr, startTimeSec);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(share, shareStr);
    env->ReleaseStringUTFChars(path, pathStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(domain, domainStr);
}

// T6.1/T6.4: lista shares de um servidor (tambem serve de "testar conexao").
// BLOQUEANTE (I/O de rede sincrono do lado Rust) — o Kotlin so deve chamar
// isto de uma coroutine em Dispatchers.IO, nunca da UI thread.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbListShares(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                  jstring username, jstring password, jstring domain) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* domainStr = env->GetStringUTFChars(domain, nullptr);

    char* result = smb_list_shares(hostStr, (int32_t)port, userStr, passStr, domainStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(domain, domainStr);

    return RustStringToJStringAndFree(env, result);
}

// T6.1/T6.4: navega um diretorio dentro de um share. Mesma ressalva de
// bloqueio da funcao acima.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbListDirectory(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                     jstring username, jstring password, jstring domain,
                                                     jstring share, jstring path) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* domainStr = env->GetStringUTFChars(domain, nullptr);
    const char* shareStr = env->GetStringUTFChars(share, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    char* result = smb_list_directory(hostStr, (int32_t)port, userStr, passStr, domainStr, shareStr, pathStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(domain, domainStr);
    env->ReleaseStringUTFChars(share, shareStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustStringToJStringAndFree(env, result);
}

// T6.4: playback FTP. Ver nota acima de start_smb_playback sobre por que as
// credenciais vao como parametros separados, nao uma URI.
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayFtp(JNIEnv* env, jobject thiz, jstring host, jint port,
                                            jstring path, jstring username, jstring password, jfloat startTimeSec) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);

    start_ftp_playback(hostStr, (int32_t)port, pathStr, userStr, passStr, startTimeSec);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(path, pathStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
}

// T6.1/T6.4: navega um diretorio num servidor FTP. BLOQUEANTE (I/O de rede
// sincrono do lado Rust) — o Kotlin so deve chamar isto de uma coroutine em
// Dispatchers.IO, nunca da UI thread.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeFtpListDirectory(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                     jstring username, jstring password, jstring path) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    char* result = ftp_list_directory(hostStr, (int32_t)port, userStr, passStr, pathStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustStringToJStringAndFree(env, result);
}

// T6.4: playback SFTP. `privateKey` pode ser uma jstring vazia (nao null,
// para evitar checagem de null extra do lado Kotlin) quando a autenticacao
// e por senha — `start_sftp_playback` (Rust) ja trata string vazia como
// "sem chave" (ver cstr_to_string + filter(!empty) em rust/bridge/src/network.rs).
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlaySftp(JNIEnv* env, jobject thiz, jstring host, jint port,
                                             jstring path, jstring username, jstring password,
                                             jstring privateKey, jstring expectedFingerprint,
                                             jfloat startTimeSec) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* keyStr = env->GetStringUTFChars(privateKey, nullptr);
    const char* fpStr = env->GetStringUTFChars(expectedFingerprint, nullptr);

    start_sftp_playback(hostStr, (int32_t)port, pathStr, userStr, passStr, keyStr, fpStr, startTimeSec);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(path, pathStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(privateKey, keyStr);
    env->ReleaseStringUTFChars(expectedFingerprint, fpStr);
}

// T6.2/T6.4: navega um diretorio num servidor SFTP. BLOQUEANTE, mesma
// ressalva de nativeFtpListDirectory.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpListDirectory(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                      jstring username, jstring password,
                                                      jstring privateKey, jstring expectedFingerprint,
                                                      jstring path) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* keyStr = env->GetStringUTFChars(privateKey, nullptr);
    const char* fpStr = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    char* result = sftp_list_directory(hostStr, (int32_t)port, userStr, passStr, keyStr, fpStr, pathStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(privateKey, keyStr);
    env->ReleaseStringUTFChars(expectedFingerprint, fpStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustStringToJStringAndFree(env, result);
}

// T6.2 / #57: Consulta host key SFTP para confirmacao TOFU sem autenticar.
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpProbeHostKey(JNIEnv* env, jobject thiz,
                                                     jstring host, jint port) {
    const char* h = env->GetStringUTFChars(host, nullptr);
    char* result = sftp_probe_host_key(h, (int32_t)port);
    env->ReleaseStringUTFChars(host, h);
    return RustStringToJStringAndFree(env, result);
}

// Drops the pooled SMB/SFTP sessions of a removed server. Does not block.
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

// T5.1/T5.4: Playback NFS
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayNfs(JNIEnv* env, jobject thiz,
                                            jstring host, jint port, jstring exportPath,
                                            jstring filePath, jint version, jfloat startTimeSec) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* expStr = env->GetStringUTFChars(exportPath, nullptr);
    const char* fileStr = env->GetStringUTFChars(filePath, nullptr);

    start_nfs_playback(hostStr, (int32_t)port, expStr, fileStr, (int32_t)version, startTimeSec);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(exportPath, expStr);
    env->ReleaseStringUTFChars(filePath, fileStr);
}

// T5.2/T5.4: Listagem de diretório NFS
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsListDirectory(JNIEnv* env, jobject thiz,
                                                     jstring host, jint port,
                                                     jstring exportPath, jstring dirPath,
                                                     jint version) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* expStr = env->GetStringUTFChars(exportPath, nullptr);
    const char* dirStr = env->GetStringUTFChars(dirPath, nullptr);

    char* result = nfs_list_directory(hostStr, (int32_t)port, expStr, dirStr, (int32_t)version);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(exportPath, expStr);
    env->ReleaseStringUTFChars(dirPath, dirStr);

    return RustStringToJStringAndFree(env, result);
}

// T5.2/T5.4: Listagem de exports NFS
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsListExports(JNIEnv* env, jobject thiz,
                                                  jstring host, jint port) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);

    char* result = nfs_list_exports(hostStr, (int32_t)port);

    env->ReleaseStringUTFChars(host, hostStr);

    return RustStringToJStringAndFree(env, result);
}

// T3.1/T3.2: Playback WebDAV
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativePlayWebdav(JNIEnv* env, jobject thiz,
                                             jstring host, jint port, jstring basePath,
                                             jstring filePath, jstring username, jstring password,
                                             jboolean useHttps, jboolean acceptInvalidCerts, jfloat startTimeSec) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* baseStr = env->GetStringUTFChars(basePath, nullptr);
    const char* fileStr = env->GetStringUTFChars(filePath, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);

    start_webdav_playback(hostStr, (int32_t)port, baseStr, fileStr, userStr, passStr,
                          useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0, startTimeSec);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(basePath, baseStr);
    env->ReleaseStringUTFChars(filePath, fileStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
}

// T3.1: Listagem de diretório WebDAV
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeWebdavListDirectory(JNIEnv* env, jobject thiz,
                                                      jstring host, jint port,
                                                      jstring basePath, jstring dirPath,
                                                      jstring username, jstring password,
                                                      jboolean useHttps, jboolean acceptInvalidCerts) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* baseStr = env->GetStringUTFChars(basePath, nullptr);
    const char* dirStr = env->GetStringUTFChars(dirPath, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);

    char* result = webdav_list_directory(hostStr, (int32_t)port, baseStr, dirStr, userStr, passStr,
                                        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(basePath, baseStr);
    env->ReleaseStringUTFChars(dirPath, dirStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);

    return RustStringToJStringAndFree(env, result);
}

// T10.1: Descoberta Automática de Servidores
extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDiscoveryScan(JNIEnv* env, jobject thiz,
                                                 jint timeoutMs) {
    char* result = discovery_scan_network((uint32_t)timeoutMs);
    return RustStringToJStringAndFree(env, result);
}

// Network thumbnails: open once, then read metadata and decode from the same session.
// BLOCKING (network + decode) -- Kotlin always calls from Dispatchers.IO.
extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeSmbThumbnailOpen(JNIEnv* env, jobject thiz,
        jstring host, jint port, jstring username, jstring password, jstring domain,
        jstring share, jstring path, jlong cancelToken) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* domainStr = env->GetStringUTFChars(domain, nullptr);
    const char* shareStr = env->GetStringUTFChars(share, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    uint64_t handle = smb_thumbnail_open(hostStr, (int32_t)port, userStr, passStr, domainStr, shareStr, pathStr, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(domain, domainStr);
    env->ReleaseStringUTFChars(share, shareStr);
    env->ReleaseStringUTFChars(path, pathStr);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeFtpThumbnailOpen(JNIEnv* env, jobject thiz,
        jstring host, jint port, jstring username, jstring password, jstring path,
        jlong cancelToken) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    uint64_t handle = ftp_thumbnail_open(hostStr, (int32_t)port, userStr, passStr, pathStr, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(path, pathStr);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeSftpThumbnailOpen(JNIEnv* env, jobject thiz,
        jstring host, jint port, jstring username, jstring password, jstring privateKey,
        jstring expectedFingerprint, jstring path, jlong cancelToken) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* keyStr = env->GetStringUTFChars(privateKey, nullptr);
    const char* fpStr = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    uint64_t handle = sftp_thumbnail_open(hostStr, (int32_t)port, userStr, passStr, keyStr, fpStr, pathStr, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(privateKey, keyStr);
    env->ReleaseStringUTFChars(expectedFingerprint, fpStr);
    env->ReleaseStringUTFChars(path, pathStr);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeNfsThumbnailOpen(JNIEnv* env, jobject thiz,
        jstring host, jint port, jstring exportPath, jstring filePath, jint version,
        jlong cancelToken) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* exportStr = env->GetStringUTFChars(exportPath, nullptr);
    const char* pathStr = env->GetStringUTFChars(filePath, nullptr);
    uint64_t handle = nfs_thumbnail_open(hostStr, (int32_t)port, exportStr, pathStr, (int32_t)version, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(exportPath, exportStr);
    env->ReleaseStringUTFChars(filePath, pathStr);
    return (jlong)handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tucavr_VRActivity_nativeWebdavThumbnailOpen(JNIEnv* env, jobject thiz,
        jstring host, jint port, jstring basePath, jstring filePath, jstring username,
        jstring password, jboolean useHttps, jboolean acceptInvalidCerts, jlong cancelToken) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* baseStr = env->GetStringUTFChars(basePath, nullptr);
    const char* pathStr = env->GetStringUTFChars(filePath, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    uint64_t handle = webdav_thumbnail_open(hostStr, (int32_t)port, baseStr, pathStr, userStr, passStr,
        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0, (uint64_t)cancelToken);
    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(basePath, baseStr);
    env->ReleaseStringUTFChars(filePath, pathStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    return (jlong)handle;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeThumbnailSessionMetadata(JNIEnv* env, jobject thiz, jlong handle) {
    return RustStringToJStringAndFree(env, thumbnail_session_metadata((uint64_t)handle));
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_tucavr_VRActivity_nativeThumbnailSessionDecode(JNIEnv* env, jobject thiz, jlong handle,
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
Java_com_tucavr_VRActivity_nativeCancelThumbnailGeneration(JNIEnv* env, jobject, jlong cancelToken) {
    cancel_thumbnail_generation((uint64_t)cancelToken);
}

// Preview de arrasto no seekbar (T-seek-ux): mesma logica de
// nativeSmbGenerateThumbnail, so que devolve N frames concatenados em vez
// de 1. outWidth/outHeight/outCount sao descartados aqui de proposito — o
// Kotlin ja sabe max_width/max_height (foi ele quem pediu) e calcula count
// como byteArray.size / (width*height*4), entao nao precisa cruzar o JNI
// de novo so pra confirmar o que ja mandou.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_tucavr_VRActivity_nativeSmbGenerateThumbnailStrip(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                              jstring username, jstring password, jstring domain,
                                                              jstring share, jstring path, jfloat intervalSeconds,
                                                              jint maxWidth, jint maxHeight) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* domainStr = env->GetStringUTFChars(domain, nullptr);
    const char* shareStr = env->GetStringUTFChars(share, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    uint32_t outWidth = 0, outHeight = 0;
    size_t outCount = 0, outLen = 0;
    uint8_t* data = smb_generate_thumbnail_strip(hostStr, (int32_t)port, userStr, passStr, domainStr, shareStr, pathStr,
                                                  (float)intervalSeconds, (uint32_t)maxWidth, (uint32_t)maxHeight,
                                                  &outWidth, &outHeight, &outCount, &outLen);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(domain, domainStr);
    env->ReleaseStringUTFChars(share, shareStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustThumbnailStripToJByteArrayAndFree(env, data, outLen);
}

// Mesma logica de nativeSmbGenerateThumbnailStrip, para um arquivo num
// servidor SFTP.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_tucavr_VRActivity_nativeSftpGenerateThumbnailStrip(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                               jstring username, jstring password, jstring privateKey,
                                                               jstring expectedFingerprint,
                                                               jstring path, jfloat intervalSeconds,
                                                               jint maxWidth, jint maxHeight) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* keyStr = env->GetStringUTFChars(privateKey, nullptr);
    const char* fpStr = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    uint32_t outWidth = 0, outHeight = 0;
    size_t outCount = 0, outLen = 0;
    uint8_t* data = sftp_generate_thumbnail_strip(hostStr, (int32_t)port, userStr, passStr, keyStr, fpStr, pathStr,
                                                   (float)intervalSeconds, (uint32_t)maxWidth, (uint32_t)maxHeight,
                                                   &outWidth, &outHeight, &outCount, &outLen);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(privateKey, keyStr);
    env->ReleaseStringUTFChars(expectedFingerprint, fpStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustThumbnailStripToJByteArrayAndFree(env, data, outLen);
}

// Interrompe uma geracao de tira de scrub ja em andamento (chamadas acima sao
// sincronas/bloqueantes — um Job.cancel() do lado Kotlin nao as interrompe).
extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeCancelScrubStrip(JNIEnv* env, jobject thiz) {
    cancel_thumbnail_strip_generation();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeProbeHttpUrl(JNIEnv* env, jobject thiz, jstring url) {
    const char* urlStr = env->GetStringUTFChars(url, nullptr);
    char* result = probe_http_url(urlStr);
    env->ReleaseStringUTFChars(url, urlStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDlnaGetDevice(JNIEnv* env, jobject thiz, jstring location) {
    const char* locStr = env->GetStringUTFChars(location, nullptr);
    char* result = dlna_get_device_description(locStr);
    env->ReleaseStringUTFChars(location, locStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDlnaBrowse(JNIEnv* env, jobject thiz, jstring controlUrl,
                                              jstring objectId, jint startIndex, jint maxCount) {
    const char* ctrlStr = env->GetStringUTFChars(controlUrl, nullptr);
    const char* objStr = env->GetStringUTFChars(objectId, nullptr);

    char* result = dlna_browse_directory(ctrlStr, objStr, (uint32_t)startIndex, (uint32_t)maxCount);

    env->ReleaseStringUTFChars(controlUrl, ctrlStr);
    env->ReleaseStringUTFChars(objectId, objStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeHlsProbeVariants(JNIEnv* env, jobject thiz, jstring url) {
    const char* urlStr = env->GetStringUTFChars(url, nullptr);
    char* result = hls_probe_variants(urlStr);
    env->ReleaseStringUTFChars(url, urlStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeDashProbeRepresentations(JNIEnv* env, jobject thiz, jstring url) {
    const char* urlStr = env->GetStringUTFChars(url, nullptr);
    char* result = dash_probe_representations(urlStr);
    env->ReleaseStringUTFChars(url, urlStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeReadMediaMetadata(JNIEnv* env, jobject thiz, jstring path) {
    const char* pathStr = env->GetStringUTFChars(path, nullptr);
    char* result = read_media_metadata(pathStr);
    env->ReleaseStringUTFChars(path, pathStr);
    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSmbReadMetadata(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                    jstring username, jstring password, jstring domain,
                                                    jstring share, jstring path) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* domainStr = env->GetStringUTFChars(domain, nullptr);
    const char* shareStr = env->GetStringUTFChars(share, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    char* result = smb_read_metadata(hostStr, (int32_t)port, userStr, passStr, domainStr, shareStr, pathStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(domain, domainStr);
    env->ReleaseStringUTFChars(share, shareStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeFtpReadMetadata(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                    jstring username, jstring password, jstring path) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    char* result = ftp_read_metadata(hostStr, (int32_t)port, userStr, passStr, pathStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeSftpReadMetadata(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                     jstring username, jstring password,
                                                     jstring privateKey, jstring expectedFingerprint,
                                                     jstring path) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);
    const char* keyStr = env->GetStringUTFChars(privateKey, nullptr);
    const char* fpStr = env->GetStringUTFChars(expectedFingerprint, nullptr);
    const char* pathStr = env->GetStringUTFChars(path, nullptr);

    char* result = sftp_read_metadata(hostStr, (int32_t)port, userStr, passStr, keyStr, fpStr, pathStr);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);
    env->ReleaseStringUTFChars(privateKey, keyStr);
    env->ReleaseStringUTFChars(expectedFingerprint, fpStr);
    env->ReleaseStringUTFChars(path, pathStr);

    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeNfsReadMetadata(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                    jstring exportPath, jstring filePath, jint version) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* exportStr = env->GetStringUTFChars(exportPath, nullptr);
    const char* pathStr = env->GetStringUTFChars(filePath, nullptr);

    char* result = nfs_read_metadata(hostStr, (int32_t)port, exportStr, pathStr, (int32_t)version);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(exportPath, exportStr);
    env->ReleaseStringUTFChars(filePath, pathStr);

    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_tucavr_VRActivity_nativeWebdavReadMetadata(JNIEnv* env, jobject thiz, jstring host, jint port,
                                                       jstring basePath, jstring filePath,
                                                       jstring username, jstring password,
                                                       jboolean useHttps, jboolean acceptInvalidCerts) {
    const char* hostStr = env->GetStringUTFChars(host, nullptr);
    const char* baseStr = env->GetStringUTFChars(basePath, nullptr);
    const char* pathStr = env->GetStringUTFChars(filePath, nullptr);
    const char* userStr = env->GetStringUTFChars(username, nullptr);
    const char* passStr = env->GetStringUTFChars(password, nullptr);

    char* result = webdav_read_metadata(hostStr, (int32_t)port, baseStr, pathStr, userStr, passStr,
                                        useHttps ? 1 : 0, acceptInvalidCerts ? 1 : 0);

    env->ReleaseStringUTFChars(host, hostStr);
    env->ReleaseStringUTFChars(basePath, baseStr);
    env->ReleaseStringUTFChars(filePath, pathStr);
    env->ReleaseStringUTFChars(username, userStr);
    env->ReleaseStringUTFChars(password, passStr);

    return RustStringToJStringAndFree(env, result);
}

extern "C" JNIEXPORT void JNICALL
Java_com_tucavr_VRActivity_nativeSetAudioTrack(JNIEnv* env, jobject thiz, jint ordinal) {
    set_desired_audio_track((uint32_t)(ordinal < 0 ? 0 : ordinal));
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

// ScreenMode e helpers estao centralizados em screen_mode.h

class VRPlayerApp : public OVRFW::XrApp {
public:
    VRPlayerApp() : OVRFW::XrApp(), m_textureId(0), m_eglImage(EGL_NO_IMAGE_KHR), m_lastBuffer(nullptr),
                    m_isVideoActive(false),
                    m_uiImageReader(nullptr), m_uiTextureId(0), m_uiEglImage(EGL_NO_IMAGE_KHR),
                    m_controlsImageReader(nullptr), m_controlsTextureId(0), m_controlsEglImage(EGL_NO_IMAGE_KHR),
                    m_modalImageReader(nullptr), m_modalTextureId(0), m_modalEglImage(EGL_NO_IMAGE_KHR),
                    m_modalAlpha(0.0f), m_modalActive(false) {
        // Ambiente "void": fundo totalmente preto, sem geometria de ambiente (T3.3)
        BackgroundColor = OVR::Vector4f(0.0f, 0.0f, 0.0f, 1.0f);
    }

    void toggle_video_state() {
        ::toggle_play_pause();
    }

    void ShowModalPanel() {
        m_modalActive = true;
    }

    void HideModalPanel() {
        m_modalActive = false;
    }

    bool IsModalActive() const {
        return m_modalActive;
    }

    void AppHandleEvent(XrEventDataBaseHeader* baseEventHeader) override {
        if (baseEventHeader->type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            // Em vez de processar imediatamente com o HeadPose desatualizado,
            // agendamos o recenter para rodar com o HeadPose fresco no proximo Update()
            m_needsOsRecenter = true;
            LOGI("VRPlayerApp: OS Recenter event recebido. Agendando reset para o proximo frame.");
        }
    }

    virtual std::vector<const char*> GetExtensions() override {
        std::vector<const char*> extensions = OVRFW::XrApp::GetExtensions();
        extensions.push_back("XR_FB_display_refresh_rate");
        return extensions;
    }

    // T4.1: registra a action de haptics (feedback ao passar/clicar em botoes da UI)
    virtual std::unordered_map<XrPath, std::vector<XrActionSuggestedBinding>> GetSuggestedBindings(
        XrInstance instance) override {
        auto bindings = OVRFW::XrApp::GetSuggestedBindings(instance);

        XrPath handSubactionPaths[2] = {LeftHandPath, RightHandPath};
        m_hapticAction = CreateAction(
            BaseActionSet,
            XR_ACTION_TYPE_VIBRATION_OUTPUT,
            "haptic_feedback",
            nullptr,
            2,
            handSubactionPaths);

        XrPath touchInteractionProfile = XR_NULL_PATH;
        xrStringToPath(instance, "/interaction_profiles/oculus/touch_controller", &touchInteractionProfile);
        bindings[touchInteractionProfile].emplace_back(
            ActionSuggestedBinding(m_hapticAction, "/user/hand/left/output/haptic"));
        bindings[touchInteractionProfile].emplace_back(
            ActionSuggestedBinding(m_hapticAction, "/user/hand/right/output/haptic"));

        return bindings;
    }

    void FireHaptic(XrPath hand, float amplitude, XrDuration durationNs) {
        if (m_hapticAction == XR_NULL_HANDLE) {
            return;
        }
        XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
        vibration.amplitude = amplitude;
        vibration.duration = durationNs;
        vibration.frequency = XR_FREQUENCY_UNSPECIFIED;

        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = m_hapticAction;
        info.subactionPath = hand;
        xrApplyHapticFeedback(GetSession(), &info, (const XrHapticBaseHeader*)&vibration);
    }

    static float MoveTowards(float current, float target, float maxDelta) {
        if (fabsf(target - current) <= maxDelta) {
            return target;
        }
        return current + (target > current ? maxDelta : -maxDelta);
    }

    // T2: todo modo que desenha a esfera (mono OU estereo) em vez do quad
    // plano — usado tanto pro dispatch de desenho (Render()) quanto pro gate
    // do recenter (T4.3, so faz sentido com a esfera ativa).
    static bool IsSphereMode(ScreenMode mode) {
        return ::IsSphereMode(mode);
    }

    // T1/T2.4/T2.5: traduz o ScreenMode atual pros uniforms que os dois
    // programas (m_stereoFlatProgram/m_sphereProgram) de fato leem. Separado
    // num metodo em vez de inline em Update() so pra nao duplicar este switch
    // entre Update() (recenter gate) e Render() (dispatch de desenho) — ver
    // chamadas em ambos.
    void UpdateScreenModeUniforms() {
        m_swapEyesF = (get_swap_eyes() != 0) ? 1.0f : 0.0f;

        switch (m_screenMode) {
            case ScreenMode::Sphere180:
            case ScreenMode::Vr180SBS:
                m_uPolar180 = 1.0f;
                break;
            case ScreenMode::Fisheye190:
            case ScreenMode::Fisheye190SBS:
                m_uPolar180 = 2.0f;
                break;
            default:
                m_uPolar180 = 0.0f;
                break;
        }

        switch (m_screenMode) {
            case ScreenMode::Sphere360SBS:
            case ScreenMode::Vr180SBS:
            case ScreenMode::Cubemap3x2SBS:
            case ScreenMode::EAC3x2SBS:
            case ScreenMode::Fisheye190SBS:
                m_sphereStereoLayout = 1.0f; // SBS
                break;
            case ScreenMode::Sphere360OU:
                m_sphereStereoLayout = 2.0f; // OU
                break;
            default:
                m_sphereStereoLayout = 0.0f; // mono
                break;
        }

        switch (m_screenMode) {
            case ScreenMode::SBS:
            case ScreenMode::SBSHalf:
                m_flatStereoLayout = 1.0f; // SBS
                break;
            case ScreenMode::OU:
            case ScreenMode::OUHalf:
                m_flatStereoLayout = 2.0f; // OU
                break;
            default:
                m_flatStereoLayout = 0.0f; // nao usado (Flat2D usa m_program, nao m_stereoFlatProgram)
                break;
        }
    }

    // T1: SBS/OU (flat, nao esferico) — mesma logica de IsSphereMode acima.
    static bool IsFlatStereoMode(ScreenMode mode) {
        switch (mode) {
            case ScreenMode::SBS:
            case ScreenMode::SBSHalf:
            case ScreenMode::OU:
            case ScreenMode::OUHalf:
                return true;
            default:
                return false;
        }
    }

    virtual bool AppInit(const xrJava* context) override {
        LOGI("VRPlayerApp::AppInit");
        return true;
    }

    // Sem isso, o decoder HW continua ocupado em segundo plano ao trocar de app no Quest.
    // So STOPPING pausa: VISIBLE e normal (guardian, notificacao, dashboard piscando) e
    // pausava o video toda hora, sentido pelo usuario como travada (achado em teste real).
    virtual void SessionStateChanged(XrSessionState state) override {
        if (state == XR_SESSION_STATE_FOCUSED) {
            on_app_focus_gained();
        } else if (state == XR_SESSION_STATE_STOPPING) {
            on_app_focus_lost();
        }
    }

    virtual void AppRenderEye(const OVRFW::ovrApplFrameIn& in, OVRFW::ovrRendererOutput& out, int eye) override {
        OVRFW::XrApp::AppRenderEye(in, out, eye);
        // Captura os DOIS olhos (nao so eye 0) — pra comparar resolucao/qualidade entre
        // eles precisa dos dois arquivos da MESMA reproducao. So limpa g_captureRequested
        // depois do ultimo olho (eye 1), senao o olho 1 nunca seria capturado.
        if (g_captureRequested.load()) {
            GLint viewport[4];
            glGetIntegerv(GL_VIEWPORT, viewport);
            int w = viewport[2], h = viewport[3];
            std::vector<uint8_t> pixels((size_t)w * h * 4);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            std::string basePath;
            { std::lock_guard<std::mutex> lock(g_capturePathMutex); basePath = g_capturePath; }
            std::string path = basePath + (eye == 0 ? ".left.ppm" : ".right.ppm");
            std::string tmpPath = path + ".tmp";
            FILE* f = fopen(tmpPath.c_str(), "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", w, h);
                // glReadPixels vem de baixo pra cima; PPM espera de cima pra baixo.
                std::vector<uint8_t> rowBuffer(w * 3);
                for (int y = h - 1; y >= 0; y--) {
                    const uint8_t* srcRow = &pixels[(size_t)(y * w) * 4];
                    for (int x = 0; x < w; x++) {
                        rowBuffer[x * 3 + 0] = srcRow[x * 4 + 0];
                        rowBuffer[x * 3 + 1] = srcRow[x * 4 + 1];
                        rowBuffer[x * 3 + 2] = srcRow[x * 4 + 2];
                    }
                    fwrite(rowBuffer.data(), 1, rowBuffer.size(), f);
                }
                fclose(f);
                rename(tmpPath.c_str(), path.c_str());
                LOGI("VRPlayerApp: frame capturado em %s (%dx%d)", path.c_str(), w, h);
            }
            if (eye == 1) g_captureRequested = false;
        }
    }

    virtual bool SessionInit() override {
        LOGI("VRPlayerApp::SessionInit");
        
        xrGetInstanceProcAddr(GetInstance(), "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction*)&m_pfnRequestDisplayRefreshRateFB);
        if (m_pfnRequestDisplayRefreshRateFB) {
            m_pfnRequestDisplayRefreshRateFB(GetSession(), 90.0f);
            LOGI("VRPlayerApp: Requested 90Hz refresh rate.");
        } else {
            LOGI("VRPlayerApp: xrRequestDisplayRefreshRateFB not found.");
        }
        
        glGenTextures(1, &m_textureId);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_textureId);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

        const char* vDirective = "";
        const char* vertexShader = R"(
            in vec3 Position;
            in vec2 TexCoord;
            out vec2 vTexCoord;
            void main() {
                gl_Position = TransformVertex(vec4(Position, 1.0));
                vTexCoord = TexCoord; // Removida a inversao, o OVRFW aparentemente ja trata isso
            }
        )";

        const char* fDirective = "#extension GL_OES_EGL_image_external_essl3 : require\n";

        // FLAG: liga/desliga o sharpen adaptativo (CAS) nos shaders de video estereo/esfera.
        // Pesquisado a pedido do usuario apos comparacao com outro player (4XVR) — formula
        // portada do AMD FidelityFX CAS simplificado (4 vizinhos, sem upsampling/FP16), ver
        // https://gpuopen.com/fidelityfx-cas/. Sharpen adapta a forca por contraste local
        // (min/max da vizinhanca), diferente do unsharp mask de peso fixo testado antes.
        constexpr bool kSharpenEnabled = true;
        const std::string fDirectiveSharpen = std::string(fDirective) +
            "#define SHARPEN_ENABLED " + (kSharpenEnabled ? "1" : "0") + "\n";
        const char* fragmentShader = R"(
            in vec2 vTexCoord;
            out vec4 FragColor;
            uniform samplerExternalOES sTexture;
            uniform float uAlpha;
            void main() {
                vec4 texColor = texture(sTexture, vTexCoord);
                FragColor = vec4(texColor.rgb, uAlpha);
            }
        )";

        OVRFW::ovrProgramParm parms[] = {
            {"sTexture", OVRFW::ovrProgramParmType::TEXTURE_SAMPLED},
            {"uAlpha", OVRFW::ovrProgramParmType::FLOAT},
        };

        m_program = OVRFW::GlProgram::Build(vDirective, vertexShader, fDirective, fragmentShader, parms, 2);

        m_surfaceDef.geo = OVRFW::BuildTesselatedQuad(2, 2, false);

        m_surfaceDef.graphicsCommand.Textures[0].texture = m_textureId;
        m_surfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_EXTERNAL_OES;
        m_surfaceDef.graphicsCommand.Program = m_program;

        // CRITICAL: Link the Textures array to the UniformData for the shader!
        m_surfaceDef.graphicsCommand.BindUniformTextures();
        // Tela de video: sempre opaca (nao participa do auto-hide/fade)
        m_surfaceDef.graphicsCommand.UniformData[1].Data = &m_videoAlpha;

        m_surfaceRender.Init();
        m_beamRenderer.Init(256, true);

        // ------------------ INITIALIZE SCRUB OVERLAY QUAD (preview de arrasto) ------------------
        // sampler2D comum, nao samplerExternalOES: os bytes chegam crus do
        // Kotlin (ver g_scrubOverlay* acima), sem extensao OES nem alpha
        // (sempre opaco quando desenhado).
        const char* scrubOverlayVertexShader = R"(
            in vec3 Position;
            in vec2 TexCoord;
            out vec2 vTexCoord;
            void main() {
                gl_Position = TransformVertex(vec4(Position, 1.0));
                vTexCoord = TexCoord;
            }
        )";
        const char* scrubOverlayFragmentShader = R"(
            in vec2 vTexCoord;
            out vec4 FragColor;
            uniform sampler2D sTexture;
            void main() {
                FragColor = texture(sTexture, vTexCoord);
            }
        )";
        OVRFW::ovrProgramParm scrubOverlayParms[] = {
            {"sTexture", OVRFW::ovrProgramParmType::TEXTURE_SAMPLED},
        };
        m_scrubOverlayProgram = OVRFW::GlProgram::Build("", scrubOverlayVertexShader, "", scrubOverlayFragmentShader, scrubOverlayParms, 1);
        m_scrubOverlaySurfaceDef.geo = OVRFW::BuildTesselatedQuad(2, 2, false);
        m_scrubOverlaySurfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_2D;
        m_scrubOverlaySurfaceDef.graphicsCommand.Program = m_scrubOverlayProgram;
        m_scrubOverlaySurfaceDef.graphicsCommand.BindUniformTextures();
        // Mesma posicao/escala exata do quad de video (ver Render()) — sem
        // depth test, senao coincide em Z com o quad de video e da z-fighting.
        m_scrubOverlaySurfaceDef.graphicsCommand.GpuState.depthEnable = false;
        m_scrubOverlaySurfaceDef.graphicsCommand.GpuState.depthMaskEnable = false;

        // ------------------ INITIALIZE STEREO FLAT QUAD (T1.1/T1.2/T1.5) ------------------
        // Programa SEPARADO de m_program (que continua servindo o quad 2D/
        // mono E os paineis de UI/controles, que NUNCA devem ser recortados
        // por olho). A descoberta que destrava isto: mesmo sem
        // GL_OVR_multiview2 (nao usado neste app — ver ScreenMode/
        // TransformVertex), o framework OVRFW ja seta um uniform inteiro
        // `ViewID` (0=esquerdo, 1=direito) em TODO draw call, uma vez por
        // olho, automaticamente — e injeta a macro `VIEW_ID` que resolve pra
        // ele (ver `TransformVertex` no header gerado por
        // OVRFW::GlProgram::Build). So precisa ser repassado do vertex pro
        // fragment shader via varying (o framework so declara isso no vertex
        // header, nao no fragment).
        const char* stereoFlatVertexShader = R"(
            in vec3 Position;
            in vec2 TexCoord;
            out vec2 vTexCoord;
            flat out int vEye;
            void main() {
                gl_Position = TransformVertex(vec4(Position, 1.0));
                vTexCoord = TexCoord;
                vEye = int(VIEW_ID);
            }
        )";

        // T1.1/T1.2: uStereoLayout escolhe SBS (recorta em X) ou OU (recorta
        // em Y) — convencao identica ao sample GLSL do doc (secao 1): olho
        // esquerdo (view 0) recebe a METADE ESQUERDA (SBS) ou SUPERIOR (OU)
        // do frame. uSwapEyes (T1.5) inverte qual metade cada olho recebe —
        // cuidado do doc (CAUTION "Olho trocado causa nausea"): o botao
        // dedicado pra isto (ver VRControlsPresentation.kt) precisa ficar
        // facil de achar justamente por causa disto.
        const char* stereoFlatFragmentShader = R"(
            in vec2 vTexCoord;
            flat in int vEye;
            out vec4 FragColor;
            uniform samplerExternalOES sTexture;
            uniform float uStereoLayout; // 1 = SBS, 2 = OU
            uniform float uSwapEyes;
            uniform float uSharpness; // 0..1, ver SHARPEN_ENABLED/kSharpenEnabled
            void main() {
                vec2 uv = vTexCoord;
                int eye = vEye;
                if (uSwapEyes > 0.5) {
                    eye = 1 - eye;
                }
                if (uStereoLayout > 1.5) {
                    uv.y = uv.y * 0.5 + float(eye) * 0.5;
                } else {
                    uv.x = uv.x * 0.5 + float(eye) * 0.5;
                }
#if SHARPEN_ENABLED
                // CAS (AMD FidelityFX Contrast Adaptive Sharpening, simplificado) — forca se
                // adapta ao contraste local (min/max da vizinhanca) em vez de peso fixo, entao
                // areas planas/ruido sao menos afetadas que bordas reais. uSharpness em [0,1].
                vec2 texel = 1.0 / vec2(textureSize(sTexture, 0));
                vec3 c = texture(sTexture, uv).rgb;
                vec3 n = texture(sTexture, uv + vec2(0.0, texel.y)).rgb;
                vec3 s = texture(sTexture, uv - vec2(0.0, texel.y)).rgb;
                vec3 e = texture(sTexture, uv + vec2(texel.x, 0.0)).rgb;
                vec3 w = texture(sTexture, uv - vec2(texel.x, 0.0)).rgb;
                vec3 mn = min(c, min(min(n, s), min(e, w)));
                vec3 mx = max(c, max(max(n, s), max(e, w)));
                vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / mx, 0.0, 1.0));
                float peak = -mix(8.0, 5.0, uSharpness);
                vec3 wgt = amp / peak;
                vec3 sharpened = ((n + s + e + w) * wgt + c) / (1.0 + 4.0 * wgt);
                FragColor = vec4(clamp(sharpened, 0.0, 1.0), 1.0);
#else
                FragColor = vec4(texture(sTexture, uv).rgb, 1.0);
#endif
            }
        )";

        OVRFW::ovrProgramParm stereoFlatParms[] = {
            {"sTexture", OVRFW::ovrProgramParmType::TEXTURE_SAMPLED},
            {"uStereoLayout", OVRFW::ovrProgramParmType::FLOAT},
            {"uSwapEyes", OVRFW::ovrProgramParmType::FLOAT},
            {"uSharpness", OVRFW::ovrProgramParmType::FLOAT},
        };
        m_stereoFlatProgram = OVRFW::GlProgram::Build(vDirective, stereoFlatVertexShader, fDirectiveSharpen.c_str(), stereoFlatFragmentShader, stereoFlatParms, 4);

        m_stereoFlatSurfaceDef.geo = OVRFW::BuildTesselatedQuad(2, 2, false);
        m_stereoFlatSurfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_EXTERNAL_OES;
        m_stereoFlatSurfaceDef.graphicsCommand.Program = m_stereoFlatProgram;
        m_stereoFlatSurfaceDef.graphicsCommand.UniformData[1].Data = &m_flatStereoLayout;
        m_stereoFlatSurfaceDef.graphicsCommand.UniformData[2].Data = &m_swapEyesF;
        m_stereoFlatSurfaceDef.graphicsCommand.UniformData[3].Data = &m_sharpness;

        // ------------------ INITIALIZE 360/180 SPHERE (T2) ------------------
        // Mesmo vertex shader do quad plano (so faz TransformVertex + repassa
        // UV) — a diferenca toda esta na GEOMETRIA (globo em vez de quad) e
        // no fragment shader (que sabe recortar o hemisferio frontal pra
        // 180). `BuildGlobe` (Render/GlGeometry.h) ja gera a malha exatamente
        // no formato que T2.1 pede: mapeamento UV equirectangular padrao,
        // resolucao 128x~70 (bem acima do minimo de 64x32 do doc, com linhas
        // extras nos polos pra reduzir artefatos de triangulos degenerados),
        // e normals apontando pra FORA (`position.Normalized()`, comentario
        // "Build it with the equirect center down -Z" no SDK). Nao precisamos
        // inverter as normals nem reconstruir a malha a mao: o CAUTION do doc
        // (secao 2) sobre "normals pra dentro" e resolvido de forma
        // equivalente desabilitando backface culling abaixo — com culling
        // desligado, a face vista de dentro da esfera renderiza
        // independente de winding/normal, sem inverter nada.
        const char* sphereVertexShader = R"(
            in vec3 Position;
            in vec2 TexCoord;
            out vec2 vTexCoord;
            flat out int vEye;
            void main() {
                gl_Position = TransformVertex(vec4(Position, 1.0));
                vTexCoord = TexCoord;
                vEye = int(VIEW_ID);
            }
        )";

        // T2.3: 180 reaproveita a MESMA esfera de 360 (opcao explicitamente
        // aceita pelo doc: "esfera completa com UV mapping limitado a 180°
        // horizontal") em vez de uma malha de semi-esfera separada. `BuildGlobe`
        // centra o texel U=0.5 em -Z (frente do usuario) e mapeia U linear
        // sobre os 360° completos; logo o hemisferio frontal (180° de longitude)
        // corresponde exatamente a U em [0.25, 0.75]. Fora dessa faixa (o
        // hemisferio de TRAS, que o video VR180 nao cobre) descarta o
        // fragmento com `discard` em vez de desenhar preto — GPU nao gasta
        // bandwidth de textura ali, e evita qualquer wrap/bleed visivel na
        // borda U=0/U=1 da malha.
        // (reaproveita `fDirective`/`vDirective` ja declarados acima para o
        // programa do quad plano — mesmo extension GLSL, sem motivo pra
        // duplicar a string.)
        // T2.4/T2.5: uStereoLayout (0=mono, 1=SBS, 2=OU) recorta por olho DEPOIS
        // do recorte polar — a ordem importa. `uv` comeca como o parametro de
        // longitude da GEOMETRIA (0..1 ao redor da esfera INTEIRA, sempre no
        // range original de vTexCoord.x); o recorte 180 (se ativo) reduz isso
        // pro hemisferio frontal, em coordenadas 0..1 relativas a esse
        // hemisferio. SO DEPOIS disso o recorte de olho reescala esse
        // resultado (360 completo OU so o hemisferio frontal) pra dentro da
        // METADE do frame FISICO que pertence a este olho — o que modela
        // corretamente um frame estereo empacotado como [olho-esq | olho-dir]
        // onde cada metade e uma copia INDEPENDENTE e completa do conteudo
        // logico (360 ou 180). Pra Vr180SBS isso assume que cada metade do
        // frame fisico segue a MESMA convencao "conteudo 180 centrado num
        // canvas logico de largura 360" que o caso mono 180 ja usa — formatos
        // VR180 reais variam bastante na pratica (equirect vs fisheye
        // double-circle); nunca validado contra um arquivo VR180 SBS real
        // nesta sessao, so raciocinado a partir do doc (secao 2, T2.3/T2.4).
        const char* sphereFragmentShader = R"(
            in vec2 vTexCoord;
            flat in int vEye;
            out vec4 FragColor;
            uniform samplerExternalOES sTexture;
            uniform float uPolar180;
            uniform float uStereoLayout; // 0 = mono, 1 = SBS, 2 = OU
            uniform float uSwapEyes;
            uniform float uSharpness; // 0..1, ver SHARPEN_ENABLED/kSharpenEnabled
            void main() {
                vec2 uv = vTexCoord;
                if (uPolar180 > 1.5) {
                    const float PI = 3.141592653589793;
                    float theta = 2.0 * PI * (vTexCoord.x - 0.5);
                    float phi   = PI * vTexCoord.y;
                    float sinPhi = sin(phi);
                    vec3 dir = vec3(sinPhi * sin(theta), cos(phi), -sinPhi * cos(theta));
                    float cosPsi = clamp(-dir.z, -1.0, 1.0);
                    float psi = acos(cosPsi);
                    const float kMaxHalfFov = 190.0 * PI / 360.0;
                    if (psi > kMaxHalfFov) {
                        discard;
                    }
                    float rho = length(dir.xy);
                    vec2 planeDir = (rho > 1e-6) ? (dir.xy / rho) : vec2(0.0, 0.0);
                    float rNorm = psi / kMaxHalfFov;
                    uv = vec2(0.5 + 0.5 * rNorm * planeDir.x, 0.5 - 0.5 * rNorm * planeDir.y);
                } else if (uPolar180 > 0.5) {
                    if (uv.x < 0.25 || uv.x > 0.75) {
                        discard;
                    }
                    uv.x = (uv.x - 0.25) * 2.0;
                }
                int eye = vEye;
                if (uSwapEyes > 0.5) {
                    eye = 1 - eye;
                }
                if (uStereoLayout > 1.5) {
                    uv.y = uv.y * 0.5 + float(eye) * 0.5;
                } else if (uStereoLayout > 0.5) {
                    uv.x = uv.x * 0.5 + float(eye) * 0.5;
                }
#if SHARPEN_ENABLED
                // CAS (AMD FidelityFX Contrast Adaptive Sharpening, simplificado) — ver
                // stereoFlatFragmentShader acima pro comentario completo da formula.
                vec2 texel = 1.0 / vec2(textureSize(sTexture, 0));
                vec3 c = texture(sTexture, uv).rgb;
                vec3 n = texture(sTexture, uv + vec2(0.0, texel.y)).rgb;
                vec3 s = texture(sTexture, uv - vec2(0.0, texel.y)).rgb;
                vec3 e = texture(sTexture, uv + vec2(texel.x, 0.0)).rgb;
                vec3 w = texture(sTexture, uv - vec2(texel.x, 0.0)).rgb;
                vec3 mn = min(c, min(min(n, s), min(e, w)));
                vec3 mx = max(c, max(max(n, s), max(e, w)));
                vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / mx, 0.0, 1.0));
                float peak = -mix(8.0, 5.0, uSharpness);
                vec3 wgt = amp / peak;
                vec3 sharpened = ((n + s + e + w) * wgt + c) / (1.0 + 4.0 * wgt);
                FragColor = vec4(clamp(sharpened, 0.0, 1.0), 1.0);
#else
                FragColor = vec4(texture(sTexture, uv).rgb, 1.0);
#endif
            }
        )";

        OVRFW::ovrProgramParm sphereParms[] = {
            {"sTexture", OVRFW::ovrProgramParmType::TEXTURE_SAMPLED},
            {"uPolar180", OVRFW::ovrProgramParmType::FLOAT},
            {"uStereoLayout", OVRFW::ovrProgramParmType::FLOAT},
            {"uSwapEyes", OVRFW::ovrProgramParmType::FLOAT},
            {"uSharpness", OVRFW::ovrProgramParmType::FLOAT},
        };
        m_sphereProgram = OVRFW::GlProgram::Build(vDirective, sphereVertexShader, fDirectiveSharpen.c_str(), sphereFragmentShader, sphereParms, 5);

        m_sphereSurfaceDef.geo = OVRFW::BuildGlobe(1.0f, 1.0f, kSphereRadius);
        m_sphereSurfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_EXTERNAL_OES;
        m_sphereSurfaceDef.graphicsCommand.Program = m_sphereProgram;
        m_sphereSurfaceDef.graphicsCommand.UniformData[1].Data = &m_uPolar180;
        m_sphereSurfaceDef.graphicsCommand.UniformData[2].Data = &m_sphereStereoLayout;
        m_sphereSurfaceDef.graphicsCommand.UniformData[3].Data = &m_swapEyesF;
        m_sphereSurfaceDef.graphicsCommand.UniformData[4].Data = &m_sharpness;
        // T2 CAUTION/IMPORTANT do doc: sem culling (camera fica DENTRO da
        // esfera — ver comentario acima sobre normals) e sem depth test/write
        // (a esfera esta "infinitamente longe", nao deve interagir com o
        // depth de paineis de UI que ja sao renderizados sem depth tambem).
        m_sphereSurfaceDef.graphicsCommand.GpuState.cullEnable = false;
        m_sphereSurfaceDef.graphicsCommand.GpuState.depthEnable = false;
        m_sphereSurfaceDef.graphicsCommand.GpuState.depthMaskEnable = false;

        // ------------------ INITIALIZE UI ------------------
        m_uiSurfaceDef.geo = OVRFW::BuildTesselatedQuad(1, 1, false);
        m_uiSurfaceDef.graphicsCommand.Program = m_program;
        m_uiSurfaceDef.graphicsCommand.UniformData[1].Data = &m_uiAlpha;
        // Auto-hide (T4.3): habilita alpha blending para o fade suave
        m_uiSurfaceDef.graphicsCommand.GpuState.blendEnable = OVRFW::ovrGpuState::BLEND_ENABLE;
        m_uiSurfaceDef.graphicsCommand.GpuState.blendSrc = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_uiSurfaceDef.graphicsCommand.GpuState.blendDst = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_uiSurfaceDef.graphicsCommand.GpuState.blendSrcAlpha = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_uiSurfaceDef.graphicsCommand.GpuState.blendDstAlpha = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_uiSurfaceDef.graphicsCommand.GpuState.depthMaskEnable = false;

        media_status_t status = AImageReader_newWithUsage(
            1024, 768, AIMAGE_FORMAT_RGBA_8888,
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
            2, &m_uiImageReader);
            
        if (status == AMEDIA_OK && m_uiImageReader) {
            LOGI("VRPlayerApp: UI ImageReader created successfully!");
            ANativeWindow* window = nullptr;
            AImageReader_getWindow(m_uiImageReader, &window);
            if (window) {
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jobject surfaceObj = ANativeWindow_toSurface(env, window);
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID setupMethod = env->GetStaticMethodID(vrActivityClass, "setupVirtualDisplay", "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
                    if (setupMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, setupMethod, java->ActivityObject, surfaceObj, 1024, 768);
                        LOGI("VRPlayerApp: setupVirtualDisplay called successfully!");
                    } else {
                        LOGI("VRPlayerApp: setupVirtualDisplay NOT FOUND!");
                    }
                    env->DeleteLocalRef(surfaceObj);
                    env->DeleteLocalRef(vrActivityClass);
                }
            }
        }

        // ------------------ INITIALIZE CONTROLS UI ------------------
        m_controlsSurfaceDef.geo = OVRFW::BuildTesselatedQuad(1, 1, false);
        m_controlsSurfaceDef.graphicsCommand.Program = m_program;
        m_controlsSurfaceDef.graphicsCommand.UniformData[1].Data = &m_controlsAlpha;
        // Auto-hide (T4.3): habilita alpha blending para o fade suave
        m_controlsSurfaceDef.graphicsCommand.GpuState.blendEnable = OVRFW::ovrGpuState::BLEND_ENABLE;
        m_controlsSurfaceDef.graphicsCommand.GpuState.blendSrc = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_controlsSurfaceDef.graphicsCommand.GpuState.blendDst = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_controlsSurfaceDef.graphicsCommand.GpuState.blendSrcAlpha = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_controlsSurfaceDef.graphicsCommand.GpuState.blendDstAlpha = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_controlsSurfaceDef.graphicsCommand.GpuState.depthMaskEnable = false;

        media_status_t controlsStatus = AImageReader_newWithUsage(
            1582, 800, AIMAGE_FORMAT_RGBA_8888,
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
            2, &m_controlsImageReader);
            
        if (controlsStatus == AMEDIA_OK && m_controlsImageReader) {
            LOGI("VRPlayerApp: Controls ImageReader created successfully!");
            ANativeWindow* window = nullptr;
            AImageReader_getWindow(m_controlsImageReader, &window);
            if (window) {
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jobject surfaceObj = ANativeWindow_toSurface(env, window);
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID setupMethod = env->GetStaticMethodID(vrActivityClass, "setupControlsVirtualDisplay", "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
                    if (setupMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, setupMethod, java->ActivityObject, surfaceObj, 1582, 800);
                        LOGI("VRPlayerApp: setupControlsVirtualDisplay called successfully!");
                    }
                    env->DeleteLocalRef(surfaceObj);
                    env->DeleteLocalRef(vrActivityClass);
                }
            }
        }

        // ------------------ INITIALIZE MODAL UI (3o Quad frontal) ------------------
        m_modalSurfaceDef.geo = OVRFW::BuildTesselatedQuad(1, 1, false);
        m_modalSurfaceDef.graphicsCommand.Program = m_program;
        m_modalSurfaceDef.graphicsCommand.UniformData[1].Data = &m_modalAlpha;
        m_modalSurfaceDef.graphicsCommand.GpuState.blendEnable = OVRFW::ovrGpuState::BLEND_ENABLE;
        m_modalSurfaceDef.graphicsCommand.GpuState.blendSrc = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_modalSurfaceDef.graphicsCommand.GpuState.blendDst = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_modalSurfaceDef.graphicsCommand.GpuState.blendSrcAlpha = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_modalSurfaceDef.graphicsCommand.GpuState.blendDstAlpha = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_modalSurfaceDef.graphicsCommand.GpuState.depthMaskEnable = false;

        media_status_t modalStatus = AImageReader_newWithUsage(
            1024, 768, AIMAGE_FORMAT_RGBA_8888,
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
            2, &m_modalImageReader);

        if (modalStatus == AMEDIA_OK && m_modalImageReader) {
            LOGI("VRPlayerApp: Modal ImageReader created successfully!");
            ANativeWindow* window = nullptr;
            AImageReader_getWindow(m_modalImageReader, &window);
            if (window) {
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jobject surfaceObj = ANativeWindow_toSurface(env, window);
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID setupMethod = env->GetStaticMethodID(vrActivityClass, "setupModalVirtualDisplay", "(Lcom/tucavr/VRActivity;Landroid/view/Surface;II)V");
                    if (setupMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, setupMethod, java->ActivityObject, surfaceObj, 1024, 768);
                        LOGI("VRPlayerApp: setupModalVirtualDisplay called successfully!");
                    } else {
                        LOGI("VRPlayerApp: setupModalVirtualDisplay NOT FOUND!");
                    }
                    env->DeleteLocalRef(surfaceObj);
                    env->DeleteLocalRef(vrActivityClass);
                }
            }
        }

        // ------------------ INITIALIZE FEEDBACK OVERLAY ------------------
        // Programa proprio: e o unico desenho do app sem textura nenhuma.
        const char* feedbackVertexShader = R"(
            in vec3 Position;
            void main() {
                gl_Position = TransformVertex(vec4(Position, 1.0));
            }
        )";
        const char* feedbackFragmentShader = R"(
            out vec4 FragColor;
            uniform float uAlpha;
            void main() {
                FragColor = vec4(1.0, 1.0, 1.0, uAlpha);
            }
        )";
        OVRFW::ovrProgramParm feedbackParms[] = {
            {"uAlpha", OVRFW::ovrProgramParmType::FLOAT},
        };
        m_feedbackProgram = OVRFW::GlProgram::Build(
            "", feedbackVertexShader, "", feedbackFragmentShader, feedbackParms, 1);

        for (uint32_t kind = 1; kind < vrplayer::kFeedbackKindCount; kind++) {
            vrplayer::FeedbackShape shape =
                vrplayer::GetFeedbackShape(static_cast<vrplayer::FeedbackKind>(kind));
            OVRFW::VertexAttribs attribs;
            std::vector<OVRFW::TriangleIndex> indices;
            attribs.position.reserve(shape.vertexCount);
            indices.reserve(shape.vertexCount);
            for (uint32_t v = 0; v < shape.vertexCount; v++) {
                attribs.position.push_back(
                    OVR::Vector3f(shape.xy[v * 2], shape.xy[v * 2 + 1], 0.0f));
                indices.push_back(static_cast<OVRFW::TriangleIndex>(v));
            }
            m_feedbackGeo[kind].Create(attribs, indices);
        }

        m_feedbackSurfaceDef.graphicsCommand.Program = m_feedbackProgram;
        m_feedbackSurfaceDef.graphicsCommand.UniformData[0].Data = &m_feedbackAlpha;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.blendEnable = OVRFW::ovrGpuState::BLEND_ENABLE;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.blendSrc = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.blendDst = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.blendSrcAlpha = OVRFW::ovrGpuState::kGL_SRC_ALPHA;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.blendDstAlpha = OVRFW::ovrGpuState::kGL_ONE_MINUS_SRC_ALPHA;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.depthEnable = false;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.depthMaskEnable = false;
        m_feedbackSurfaceDef.graphicsCommand.GpuState.cullEnable = false;

        // INICIAR VÍDEO DE TESTE AUTOMATICAMENTE
        LOGI("VRPlayerApp: Iniciando vídeo de teste automaticamente!");
        start_video_playback("/sdcard/Android/data/com.tucavr/files/test.mp4", 0.0f);

        return true;
    }

    virtual void Update(const OVRFW::ovrApplFrameIn& in) override {
        // Metricas de performance (docs/DEBUGGING.md) — FPS suavizado (media
        // movel exponencial) e deteccao de stutter/freeze a partir do
        // DeltaSeconds que o OVRFW ja calcula por frame. `in.DeltaSeconds`
        // reflete o tempo real entre chamadas de Update (nao so o intervalo
        // "alvo" do compositor), entao um valor alto aqui indica de fato que
        // o app CPU-side/GPU-side ficou preso (ex.: decode bloqueando,
        // vkQueueWaitIdle/glFinish demorado) — nao so reprojection do runtime.
        if (in.DeltaSeconds > 0.0f) {
            m_lastFrameMs = in.DeltaSeconds * 1000.0f;
            float instFps = 1.0f / in.DeltaSeconds;
            m_smoothedFps = (m_smoothedFps <= 0.0f) ? instFps : (m_smoothedFps * 0.9f + instFps * 0.1f);
            if (m_smoothedFps > 90.0f) {
                m_smoothedFps = 90.0f;
            }
            if (m_lastFrameMs > kFreezeThresholdMs) {
                m_freezeCount++;
                LOGE("VRPlayerApp: FREEZE detectado — frame levou %.0fms", m_lastFrameMs);
            } else if (m_lastFrameMs > kStutterThresholdMs) {
                m_stutterCount++;
                LOGW("VRPlayerApp: stutter — frame levou %.1fms", m_lastFrameMs);
            }

            // Video "congelado" (mesmo frame repetido) e diferente de freeze
            // do loop de render (acima) — ver comentario no campo
            // m_msSinceLastVideoFrame. So loga uma vez por episodio (nao a
            // cada frame parado), reseta quando um frame novo chega de fato
            // (bloco de troca de buffer, mais abaixo nesta funcao).
            //
            // So acumula com o playback tocando: com o video pausado
            // (get_playback_is_playing() == 0) o decoder Rust legitimamente para de
            // produzir frames novos — isso NAO e um stall de decode/rede. Sem este
            // guard, qualquer pausa mais longa que kVideoStallThresholdMs virava um
            // falso positivo em videoStallCount/video_status ao retomar.
            if (get_playback_is_playing() != 0) {
                m_msSinceLastVideoFrame += m_lastFrameMs;
                if (m_msSinceLastVideoFrame > kVideoStallThresholdMs) {
                    m_videoFps = 0.0f;
                    if (m_lastBuffer != nullptr && !m_videoStallLogged) {
                        m_videoStallLogged = true;
                        LOGW("VRPlayerApp: video sem frame novo ha %.0fms (decode/rede travado)",
                             m_msSinceLastVideoFrame);
                    }
                }
            }

            // decFps: taxa real de decode (Rust), amostrada a ~1Hz — ver
            // comentario no campo m_decodedFps.
            m_decodedFpsPollAccumMs += m_lastFrameMs;
            if (m_decodedFpsPollAccumMs >= kDecodedFpsPollIntervalMs) {
                float pollSec = m_decodedFpsPollAccumMs / 1000.0f;
                if (pollSec < 0.001f) pollSec = 0.001f;

                uint64_t currentCount = get_video_frames_decoded_count();
                m_decodedFps = (currentCount >= m_lastDecodedFrameCount)
                    ? ((currentCount - m_lastDecodedFrameCount) / pollSec)
                    : 0.0f;
                m_lastDecodedFrameCount = currentCount;

                uint64_t outputCount = get_video_frames_output_count();
                m_outputFps = (outputCount >= m_lastOutputFrameCount)
                    ? ((outputCount - m_lastOutputFrameCount) / pollSec)
                    : 0.0f;
                m_lastOutputFrameCount = outputCount;

                uint64_t droppedCount = get_video_frames_dropped_count();
                m_droppedFps = (droppedCount >= m_lastDroppedFrameCount)
                    ? ((droppedCount - m_lastDroppedFrameCount) / pollSec)
                    : 0.0f;
                m_lastDroppedFrameCount = droppedCount;

                uint64_t netBytes = get_network_bytes_read();
                float netMB = (netBytes >= m_lastNetworkBytes)
                    ? ((netBytes - m_lastNetworkBytes) / (1024.0f * 1024.0f))
                    : 0.0f;
                m_netMBs = netMB / pollSec;
                m_lastNetworkBytes = netBytes;

                m_videoQueueDepth = get_video_queue_depth();

                // Diagnostico do gargalo de throughput
                // (docs/NETWORK-IO-PERFORMANCE.md secao 7) — ver comentario
                // equivalente em vr_player_app_vulkan.cpp.
                if (m_lastNetworkBytes > 0 || get_network_blocks_fetched() > 0) {
                    LOGI("net: %.2fMB/s blockFetchMs=%.0f blocksFetched=%llu blocksDiscarded=%llu q=%u",
                        m_netMBs, get_network_last_block_fetch_ms(),
                        (unsigned long long)get_network_blocks_fetched(),
                        (unsigned long long)get_network_blocks_discarded(),
                        m_videoQueueDepth);
                }

                m_decodedFpsPollAccumMs = 0.0f;
            }

            // T14.2: Polling de status térmico (~1Hz) para ajuste dinâmico de taxa de atualização
            uint32_t currentThermal = get_thermal_level();
            if (currentThermal != m_thermalLevel) {
                m_thermalLevel = currentThermal;
                if (m_pfnRequestDisplayRefreshRateFB) {
                    float targetFps = (m_thermalLevel >= 3) ? 72.0f : 90.0f;
                    m_pfnRequestDisplayRefreshRateFB(GetSession(), targetFps);
                    LOGI("VRPlayerApp: Nível térmico alterado para %u -> refresh rate %.0fHz", m_thermalLevel, targetFps);
                }
            }
        }

        // Se o OS aplicou um recenter, calibra a altura da UI para os olhos na nova origem
        if (m_needsOsRecenter) {
            OVR::Vector3f fwd = in.HeadPose.Rotation.Rotate(OVR::Vector3f(0.0f, 0.0f, -1.0f));
            // atan2f(fwd.x, -fwd.z) (formula original) rotaciona o conteudo
            // 180 graus do lado errado — confirmado via OVR::Matrix4f::RotationY
            // (OVR_Math.h: Transform(0,0,-1) = (-sin, 0, -cos) pro angulo
            // usado como entrada) e via bug reportado em teste real de
            // hardware (paineis/tela ficando fora do campo de visao em vez
            // de na frente do usuario apos o recenter). Corrigido negando o
            // argumento X do atan2 — equivale a inverter o sinal do angulo.
            m_sceneYawOffset = atan2f(-fwd.x, -fwd.z);
            m_sceneTranslationOffset = in.HeadPose.Translation;
            m_sceneTranslationOffset.y = in.HeadPose.Translation.y - 1.5f;
            m_needsOsRecenter = false;
        }

        // Rastreamento de cabeça para o processador de áudio espacial (Rust)
        set_head_pose_orientation(
            in.HeadPose.Rotation.x,
            in.HeadPose.Rotation.y,
            in.HeadPose.Rotation.z,
            in.HeadPose.Rotation.w
        );

        static bool prevA = false;
        static bool prevX = false;
        static bool prevB = false;
        static bool prevY = false;
        static bool prevTrigger = false;
        bool currA = (in.AllButtons & OVRFW::ovrApplFrameIn::kButtonA) != 0;
        bool currX = (in.AllButtons & OVRFW::ovrApplFrameIn::kButtonX) != 0;
        bool currB = (in.AllButtons & OVRFW::ovrApplFrameIn::kButtonB) != 0;
        bool currY = (in.AllButtons & OVRFW::ovrApplFrameIn::kButtonY) != 0;
        bool currTrigger = in.LeftRemoteIndexClick || in.RightRemoteIndexClick || (in.AllButtons & OVRFW::ovrApplFrameIn::kTrigger) != 0;

        // --- RAYCAST FOR UI TOUCH (T4.1) ---
        bool useLeft = vrplayer::ShouldUseLeftPointer(
            vrplayer::SanitizeDominantHandMode(g_dominantHandMode.load()), in.LeftRemoteTracked, in.RightRemoteTracked,
            in.LeftRemoteIndexTrigger > 0.1f || in.LeftRemoteIndexClick);
        OVR::Vector3f rayOrigin = useLeft ? in.LeftRemotePointPose.Translation : in.RightRemotePointPose.Translation;
        OVR::Vector3f rawRayDir = (useLeft ? in.LeftRemotePointPose.Rotation : in.RightRemotePointPose.Rotation) * OVR::Vector3f(0.0f, 0.0f, -1.0f);

        // Dead zone/smoothing: o ray do controller tremula naturalmente; suaviza a
        // direcao com uma media movel exponencial para evitar que o cursor/laser fique
        // tremendo, sem introduzir lag perceptivel.
        if (!m_rayDirInitialized) {
            m_smoothedRayDir = rawRayDir;
            m_rayDirInitialized = true;
        } else {
            float smoothT = std::min(1.0f, in.DeltaSeconds * 18.0f);
            m_smoothedRayDir = m_smoothedRayDir * (1.0f - smoothT) + rawRayDir * smoothT;
            m_smoothedRayDir.Normalize();
        }
        const OVR::Vector3f& rayDir = m_smoothedRayDir;

        // Painel do File Browser: billboard - sempre virado para a cabeca do usuario (T4.5)
        // Distancia/escala aumentadas na revisao pos-migracao — os valores
        // originais (-2.2,1.5,-1.5 / escala 0.8x0.6) colocavam o painel a
        // ~2.66m de distancia com so 0.8m de largura, um angulo visual
        // pequeno demais (~17 graus) pro texto ficar legivel — bug
        // reportado em teste real de hardware ("muito longe, nao da pra ler
        // o texto"). Agora ~1.64m de distancia, 50% maior (1.2x0.9,
        // mantendo a proporcao 4:3 da textura 1024x768 — ver kUiTexWidth/
        // kUiTexHeight no caminho Vulkan).
        OVR::Vector3f baseUiPos(-1.3f, 1.5f, -1.0f);
        OVR::Vector3f uiPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(baseUiPos);
        OVR::Vector3f toHead = in.HeadPose.Translation - uiPos;
        toHead.y = 0.0f;
        float toHeadLen = sqrtf(toHead.x * toHead.x + toHead.z * toHead.z);
        float uiYaw = (toHeadLen > 1e-4f) ? atan2f(toHead.x / toHeadLen, toHead.z / toHeadLen) : 0.7f;
        m_uiTransform = OVR::Matrix4f::Translation(uiPos) * OVR::Matrix4f::RotationY(uiYaw) * OVR::Matrix4f::Scaling(1.2f, 0.9f, 1.0f);
        OVR::Vector3f uiPlaneCenter = uiPos;
        OVR::Vector3f uiPlaneNormal = OVR::Matrix4f::RotationY(uiYaw).Transform(OVR::Vector3f(0, 0, 1));

        // Painel de controles: fica logo abaixo da tela, com leve inclinacao fixa.
        // Mesmo ajuste de distancia/escala do painel de UI acima (proporcao
        // 2.667:1 da textura 1024x384 preservada: 1.2x0.45).
        OVR::Vector3f baseControlsPos(0.0f, 0.4f, -1.3f);
        OVR::Vector3f worldControlsPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(baseControlsPos);
        m_controlsTransform = OVR::Matrix4f::Translation(worldControlsPos) * OVR::Matrix4f::RotationY(m_sceneYawOffset) * OVR::Matrix4f::RotationX(-0.3f) * OVR::Matrix4f::Scaling(1.582f, 0.8f, 1.0f);
        OVR::Vector3f cPlaneCenter = worldControlsPos;
        OVR::Vector3f cPlaneNormal = OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(OVR::Matrix4f::RotationX(-0.3f).Transform(OVR::Vector3f(0, 0, 1)));

        // Painel modal frontal flutuante (3o Quad): alinhado com a tela de video no centro da cena
        if (g_modalPanelShowRequested.exchange(false)) {
            m_modalActive = true;
        }
        if (g_modalPanelHideRequested.exchange(false)) {
            m_modalActive = false;
        }
        g_modalPanelActive.store(m_modalActive);

        OVR::Vector3f baseModalPos(0.0f, 1.35f, -1.35f);
        OVR::Vector3f worldModalPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(baseModalPos);
        m_modalTransform = OVR::Matrix4f::Translation(worldModalPos) * OVR::Matrix4f::RotationY(m_sceneYawOffset) * OVR::Matrix4f::Scaling(1.2f, 0.9f, 1.0f);
        OVR::Vector3f modalPlaneCenter = worldModalPos;
        OVR::Vector3f modalPlaneNormal = OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(OVR::Vector3f(0, 0, 1));

        // T1.4/T2: polling barato do modo 3D (o Rust bridge e quem guarda o
        // estado real — ver cycle_3d_mode/get_3d_mode). Os uniforms derivados
        // do modo (uPolar180/uStereoLayout/uSwapEyes pros dois programas) sao
        // recalculados aqui a cada frame em vez de so na troca de modo,
        // porque e mais simples que adicionar um segundo caminho de callback
        // so pra isso — o custo e irrelevante (uns poucos ifs).
        ScreenMode newScreenMode = static_cast<ScreenMode>(get_3d_mode());
        bool screenModeChanged = newScreenMode != m_screenMode;
        m_screenMode = newScreenMode;
        UpdateScreenModeUniforms();
        if (screenModeChanged) {
            LOGI("VRPlayerApp: ScreenMode -> %s (stereoLayout flat=%.0f esfera=%.0f, polar180=%.0f, swapEyes=%.0f)",
                ScreenModeName(m_screenMode), m_flatStereoLayout, m_sphereStereoLayout,
                m_uPolar180, m_swapEyesF);
        }

        {
            float initYaw = 0.0f;
            float initPitch = 0.0f;
            float initRoll = 0.0f;
            if (consume_initial_orientation(&initYaw, &initPitch, &initRoll) != 0) {
                // Aplica rotacao de yaw apenas a esfera de video. Pitch e roll sao ignorados
                // para manter o horizonte nivelado e prevenir enjoo em VR.
                m_videoSphereYawOffset = -initYaw;
                LOGI("VRPlayerApp: Applied initial sphere orientation from metadata (yaw=%.2f rad)", initYaw);
            }
        }

        // T2.6: a esfera acompanha a TRANSLACAO da cabeca (o usuario sempre
        // fica no centro dela) mas NAO a rotacao — a rotacao "de olhar ao
        // redor" ja acontece de graca via viewProjection[eye] em
        // TransformVertex, igual pra qualquer outro objeto da cena (mesmo
        // motivo pelo qual T4.1-T4.4 nunca precisaram ler orientacao de
        // cabeca manualmente: OVRFW ja aplica isso no pipeline padrao).
        // Ignorar a rotacao da cabeca aqui e o que T4.4 pede: conteudo 360
        // nao tem paralaxe, entao so a translacao (pra manter o usuario
        // "dentro" da esfera mesmo andando fisicamente no espaco do
        // Guardian) importa. `m_sceneYawOffset` e o unico ajuste manual de
        // rotacao, aplicado so pelo recenter (T4.3, abaixo).
        const float sphereYaw = m_sceneYawOffset + (IsSphereMode(m_screenMode) ? m_videoSphereYawOffset : 0.0f);
        m_sphereTransform = OVR::Matrix4f::Translation(in.HeadPose.Translation) * OVR::Matrix4f::RotationY(sphereYaw);

        // Tela de video (usada apenas para detectar "apontando para a tela" -> mostra controles)
        OVR::Vector3f worldScreenPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(m_screenPosition);
        OVR::Matrix4f screenTransform = OVR::Matrix4f::Translation(worldScreenPos) * OVR::Matrix4f::RotationY(m_sceneYawOffset) * OVR::Matrix4f::Scaling(m_screenScale.x, m_screenScale.y, 1.0f);

        OVR::Vector3f pointerEnd = rayOrigin + rayDir * 10.0f;

        static float lastUvX = 0.0f;
        static float lastUvY = 0.0f;
        static int activePanel = 0; // 0=None, 1=FileBrowser (Home/Arquivos/Rede/Player), 2=Controls
        static bool isTouchDown = false;

        // Intersecao raio-quad generica: retorna t (>0) se acertou dentro dos limites do
        // quad (-1..1 em espaco local), ou -1 caso contrario. Preenche outU/outV com as
        // coordenadas normalizadas de UV do ponto de acerto.
        auto rayHitsQuad = [&](const OVR::Matrix4f& transform,
                                const OVR::Vector3f& normal,
                                const OVR::Vector3f& center,
                                float& outU,
                                float& outV) -> float {
            float d = normal.Dot(rayDir);
            if (fabs(d) <= 0.001f) {
                return -1.0f;
            }
            float t = normal.Dot(center - rayOrigin) / d;
            if (t <= 0.0f) {
                return -1.0f;
            }
            OVR::Vector3f hitPoint = rayOrigin + rayDir * t;
            OVR::Vector3f localHit = transform.Inverted().Transform(hitPoint);
            if (localHit.x < -1.0f || localHit.x > 1.0f || localHit.y < -1.0f || localHit.y > 1.0f) {
                return -1.0f;
            }
            outU = (localHit.x + 1.0f) * 0.5f;
            outV = (1.0f - localHit.y) * 0.5f;
            return t;
        };

        int currentHitPanel = 0;
        float minT = 10.0f;
        float u = 0.0f, v = 0.0f;

        float tModal = (m_modalAlpha > 0.01f) ? rayHitsQuad(m_modalTransform, modalPlaneNormal, modalPlaneCenter, u, v) : -1.0f;

        // Foco exclusivo no modal se ativo e visivel
        if (m_modalActive && m_modalAlpha > 0.5f) {
            if (tModal > 0.0f && tModal < minT) {
                currentHitPanel = 3;
                minT = tModal;
                pointerEnd = rayOrigin + rayDir * tModal;
                if (!isTouchDown || activePanel == 3) {
                    lastUvX = u;
                    lastUvY = v;
                }
            } else {
                currentHitPanel = 0;
            }
        } else {
            float tUi = rayHitsQuad(m_uiTransform, uiPlaneNormal, uiPlaneCenter, u, v);
            if (tUi > 0.0f && tUi < minT) {
                currentHitPanel = 1;
                minT = tUi;
                pointerEnd = rayOrigin + rayDir * tUi;
                if (!isTouchDown || activePanel == 1) {
                    lastUvX = u;
                    lastUvY = v;
                }
            }

            float tControls = rayHitsQuad(m_controlsTransform, cPlaneNormal, cPlaneCenter, u, v);
            if (tControls > 0.0f && tControls < minT) {
                currentHitPanel = 2;
                minT = tControls;
                pointerEnd = rayOrigin + rayDir * tControls;
                if (!isTouchDown || activePanel == 2) {
                    lastUvX = u;
                    lastUvY = v;
                }
            }
        }

        bool hitScreen = false;
        bool hasRay = in.LeftRemoteTracked || in.RightRemoteTracked;
        if (IsSphereMode(m_screenMode)) {
            hitScreen = hasRay && (rayDir.z < -0.1f);
        } else {
            float screenU = 0.0f, screenV = 0.0f;
            OVR::Vector3f screenNormal = OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(OVR::Vector3f(0, 0, 1));
            hitScreen = rayHitsQuad(screenTransform, screenNormal, worldScreenPos, screenU, screenV) > 0.0f;
        }

        // --- T4.3: auto-hide dos paineis ---
        bool keyboardActive = get_keyboard_active() != 0;
        if (g_requestUiPanelVisible.exchange(false)) {
            m_uiIdleTime = 0.0f;
        }
        if (g_requestUiPanelHidden.exchange(false)) {
            m_uiAlpha = 0.0f;
            m_uiIdleTime = kUiAutoHideSeconds;
            if (currentHitPanel == 1) {
                currentHitPanel = 0;
            }
        }
        if (g_requestControlsPanelVisible.exchange(false)) {
            if (m_isVideoActive) {
                m_controlsIdleTime = 0.0f;
                m_controlsAlpha = 1.0f;
            }
        }
        bool isPlaying = get_playback_is_playing() != 0;
        bool isVideoPlaying = m_isVideoActive && isPlaying;
        if (!isVideoPlaying) {
            if (m_uiAlpha > 0.01f) {
                m_uiIdleTime = 0.0f;
            }
        } else {
            if (m_uiAlpha > 0.01f && (currentHitPanel == 1 || keyboardActive)) {
                m_uiIdleTime = 0.0f;
            } else {
                m_uiIdleTime += in.DeltaSeconds;
            }
        }

        // Se o vídeo estiver pausado, o painel de controles e o botão de pause não devem sumir por auto-hide
        if (m_isVideoActive && (currentHitPanel == 2 || hitScreen || !isPlaying)) {
            m_controlsIdleTime = 0.0f;
        } else {
            m_controlsIdleTime += in.DeltaSeconds;
        }
        float uiTargetAlpha = (m_uiIdleTime < kUiAutoHideSeconds) ? 1.0f : 0.0f;
        float controlsTargetAlpha = (m_controlsIdleTime < kUiAutoHideSeconds) ? 1.0f : 0.0f;
        if (!m_isVideoActive) {
            controlsTargetAlpha = 0.0f;
            m_controlsIdleTime = kUiAutoHideSeconds;
            m_controlsAlpha = 0.0f;
        }
        float modalTargetAlpha = m_modalActive ? 1.0f : 0.0f;
        float fadeStep = in.DeltaSeconds / kUiFadeDuration;
        m_uiAlpha = MoveTowards(m_uiAlpha, uiTargetAlpha, fadeStep);
        m_controlsAlpha = MoveTowards(m_controlsAlpha, controlsTargetAlpha, fadeStep);
        m_modalAlpha = MoveTowards(m_modalAlpha, modalTargetAlpha, fadeStep);

        // Mesmo fade dos paineis acima, so que o alvo cai sozinho por tempo.
        UpdateFeedbackOverlay(in.DeltaSeconds, fadeStep);

        // So despacha toque/hover para um painel que esteja de fato visivel (evita
        // "clique invisivel" em um painel escondido pelo auto-hide); a deteccao
        // geometrica acima continua sempre ativa para poder trazer o painel de volta.
        bool uiVisible = m_uiAlpha > 0.5f;
        bool controlsVisible = m_controlsAlpha > 0.5f;
        bool modalVisible = m_modalAlpha > 0.5f;
        int dispatchHitPanel = 0;
        if (currentHitPanel == 3 && modalVisible) {
            dispatchHitPanel = 3;
        } else if (currentHitPanel == 1 && uiVisible) {
            dispatchHitPanel = 1;
        } else if (currentHitPanel == 2 && controlsVisible) {
            dispatchHitPanel = 2;
        }

        int action = -1;
        if (currTrigger && !prevTrigger && dispatchHitPanel != 0) {
            action = 0; // DOWN
            isTouchDown = true;
            activePanel = dispatchHitPanel;
        } else if (!currTrigger && prevTrigger && isTouchDown) {
            action = 1; // UP
            isTouchDown = false;
        } else if (currTrigger && isTouchDown) {
            action = 2; // MOVE
        } else if (dispatchHitPanel != 0 && !isTouchDown) {
            action = 7; // HOVER_MOVE
            activePanel = dispatchHitPanel;
        }

        if (action != -1) {
            int targetPanel = (action == 7) ? dispatchHitPanel : activePanel;
            if (targetPanel != 0) {
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java && java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    // Fase 2: o painel de rede nao tem mais quad/dispatch proprio —
                    // sua UI agora mora dentro do mesmo quad do Home/File Browser
                    // (activePanel == 1), entao todo toque nesse painel (incluindo
                    // as telas de Rede) roteia por "dispatchVRTouch", igual antes.
                    const char* methodName = (targetPanel == 3) ? "dispatchModalVRTouch"
                                           : ((targetPanel == 1) ? "dispatchVRTouch" : "dispatchControlsVRTouch");
                    jmethodID touchMethod = env->GetStaticMethodID(vrActivityClass, methodName, "(Lcom/tucavr/VRActivity;FFI)V");
                    if (touchMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, touchMethod, java->ActivityObject, lastUvX, lastUvY, action);
                    }
                    env->DeleteLocalRef(vrActivityClass);
                }
            }
            if (action == 1) {
                activePanel = 0;
            }
        }

        // Haptics (T4.1): pulso leve ao comecar a passar sobre um botao (hover-enter),
        // pulso mais forte ao clicar (trigger down).
        if (dispatchHitPanel != 0 && dispatchHitPanel != m_lastHoverPanel) {
            FireHaptic(RightHandPath, 0.25f, XR_MIN_HAPTIC_DURATION);
        }
        m_lastHoverPanel = dispatchHitPanel;
        if (action == 0) {
            FireHaptic(RightHandPath, 0.6f, 20000000 /* 20ms */);
        }

        // Remove active beam handle each frame
        if (m_beamHandle != OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE) {
            m_beamRenderer.RemoveBeam(m_beamHandle);
            m_beamHandle = OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE;
        }
        if (dispatchHitPanel != 0 && minT > 0.0f) {
            m_beamHandle = m_beamRenderer.AddBeam(in, 0.015f, rayOrigin, pointerEnd, OVR::Vector4f(0.0f, 0.5f, 1.0f, 1.0f));
        }

        // Cursor/reticle no ponto de acerto: o laser sozinho termina "no
        // vazio", o que dificulta mirar em botoes pequenos com precisao
        // (feedback de usuario em validacao real). `ovrBeamRenderer` (a
        // classe ja usada acima pro laser) nao tem uma API de "ponto"
        // dedicada, e uma 1a tentativa de simular um disco com UM segmento
        // curto ficou quase invisivel: o fragment shader parametrico do
        // beam (BeamRenderer.cpp, sem atlas de textura — o overload que
        // usamos) SEMPRE desvanece a opacidade de 1.0 no `StartPos` (UV.y=0)
        // ate 0.0 no `EndPos` (UV.y=1) — e o efeito de "laser sumindo ao
        // longe", mas aplicado a um segmento de 1cm isso rendeia metade
        // dele quase transparente, nao um disco solido. Correcao: DOIS
        // segmentos que COMPARTILHAM o mesmo StartPos (exatamente
        // `pointerEnd`, onde a opacidade e sempre 1.0 pelos dois), cada um
        // se estendendo um pouco pra um lado (ver `headUp` abaixo pro eixo
        // escolhido e por que nao pode ser `rayDir`) — a uniao das duas
        // metades opacas cobre o ponto de acerto de forma simetrica em vez
        // de so um lado dele. So desenhado quando o raio esta de fato sobre
        // um painel visivel e interativo (`dispatchHitPanel`).
        if (m_cursorDotHandle != OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE) {
            m_beamRenderer.RemoveBeam(m_cursorDotHandle);
            m_cursorDotHandle = OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE;
        }
        if (m_cursorDotHandle2 != OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE) {
            m_beamRenderer.RemoveBeam(m_cursorDotHandle2);
            m_cursorDotHandle2 = OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE;
        }
        if (dispatchHitPanel != 0) {
            // Vira "risco" fino em vez de disco quando o segmento aponta
            // quase na mesma direcao que a camera olha pra ele — o
            // billboard do BeamRenderer calcula a largura como
            // `beamDir.Cross(viewToCenter)` (ver BeamRenderer.cpp, Frame()),
            // e produto vetorial de dois vetores quase PARALELOS tende a
            // zero. `rayDir` (direcao do laser) e quase sempre proximo da
            // direcao em que a cabeca esta olhando (o usuario olha pra onde
            // aponta) — exatamente o caso degenerado. Usar o "para cima" da
            // cabeca como eixo dos 2 mini-segmentos em vez de `rayDir`
            // evita isso: `headUp` e sempre ~perpendicular a direcao de
            // visao por construcao, entao o produto vetorial nunca colapsa
            // no uso normal (so degeneraria se o usuario estivesse olhando
            // reto pra cima/baixo ao longo do proprio eixo up da cabeca pro
            // alvo, caso extremo que nao ocorre apontando pra um painel a
            // frente).
            OVR::Vector3f headUp = in.HeadPose.Rotation.Rotate(OVR::Vector3f(0.0f, 1.0f, 0.0f));
            const float kDotWidth = 0.02f;
            const float kDotHalfLength = 0.001f;
            OVR::Vector3f nearEnd = pointerEnd - headUp * kDotHalfLength;
            OVR::Vector3f farEnd = pointerEnd + headUp * kDotHalfLength;
            m_cursorDotHandle = m_beamRenderer.AddBeam(in, kDotWidth, pointerEnd, farEnd, OVR::Vector4f(0.0f, 1.0f, 1.0f, 1.0f));
            m_cursorDotHandle2 = m_beamRenderer.AddBeam(in, kDotWidth, pointerEnd, nearEnd, OVR::Vector4f(0.0f, 1.0f, 1.0f, 1.0f));
        }

        // Se o modal estiver ativo, fechar ao clicar fora ou apertar B/Y
        if (m_modalActive) {
            if (((currTrigger && !prevTrigger && dispatchHitPanel == 0) ||
                 (currB && !prevB) || (currY && !prevY)) && !keyboardActive) {
                m_modalActive = false;
                g_modalPanelActive.store(false);
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java && java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID dismissMethod = env->GetStaticMethodID(vrActivityClass, "dismissModalFromNative", "(Lcom/tucavr/VRActivity;)V");
                    if (dismissMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, dismissMethod, java->ActivityObject);
                    }
                    env->DeleteLocalRef(vrActivityClass);
                }
            }
        } else {
            // T4.4: A (direita) ou X (esquerda) = Play/Pause. Trigger fora de qualquer
            // painel visivel tambem funciona como atalho de play/pause.
            if (((currA && !prevA) || (currX && !prevX) || (currTrigger && !prevTrigger && dispatchHitPanel == 0)) && !keyboardActive) {
                LOGI("USER PRESSED PLAY/PAUSE!");
                toggle_video_state();
                m_controlsIdleTime = 0.0f;
                m_controlsAlpha = 1.0f;
            }

            // T4.4: B (direita) ou Y (esquerda) = Menu/Back -> alterna a visibilidade do
            // painel do File Browser instantaneamente (sem esperar o auto-hide).
            if ((currB && !prevB) || (currY && !prevY)) {
                bool isCurrentlyVisible = m_uiIdleTime < kUiAutoHideSeconds;
                m_uiIdleTime = isCurrentlyVisible ? kUiAutoHideSeconds : 0.0f;
                m_controlsIdleTime = 0.0f;
            }
        }

        prevA = currA;
        prevX = currX;
        prevTrigger = currTrigger;
        prevB = currB;
        prevY = currY;

        // Fase 2: o botao Menu (esquerdo) antes abria/fechava o quad de rede
        // dedicado (removido — Rede agora mora dentro do quad do Home). Decisao
        // de produto (ver relatorio da Fase 2): em vez de deixar Menu sem
        // binding, ele passa a fazer a MESMA coisa que B/Y (alterna a
        // visibilidade do quad unico do Home). E redundante com B/Y, mas
        // inofensivo — e evita "quebrar" um botao que usuarios podem ja ter o
        // habito de apertar para abrir alguma UI. Se isso se provar confuso em
        // uso real (headset fisico), a alternativa e nao dar bind nenhum a
        // Menu; ver TODO acima do dono do produto revisar.
        static bool prevMenu = false;
        bool currMenu = (in.AllButtons & OVRFW::ovrApplFrameIn::kButtonMenu) != 0;
        // T4.3: long-press no Menu = recenter (so faz sentido com a esfera
        // 360/180 ativa). Short-press continua fazendo o toggle de
        // visibilidade do painel Home, comportamento da Fase 2 documentado
        // acima — a unica mudanca e que agora isso so dispara no RELEASE, e
        // so se o long-press de recenter nao tiver disparado durante o hold.
        if (currMenu) {
            m_menuHoldTime += in.DeltaSeconds;
            if (!m_recenterFiredThisHold && m_menuHoldTime >= kRecenterHoldSeconds) {
                // Gira a cena inteira para que a direcao atual da cabeca vire a
                // nova "frente" do conteudo (T4.3: "util quando o conteudo
                // esta girado em relacao ao usuario"). Sinal do angulo estava
                // errado (girava 180 graus do lado errado — bug confirmado em
                // teste real de hardware: paineis/tela ficavam fora do campo
                // de visao em vez de na frente do usuario). Ver comentario
                // equivalente no bloco de recenter do OS acima.
                OVR::Vector3f fwd = in.HeadPose.Rotation.Rotate(OVR::Vector3f(0.0f, 0.0f, -1.0f));
                m_sceneYawOffset = atan2f(-fwd.x, -fwd.z);
                m_sceneTranslationOffset = in.HeadPose.Translation;
                m_sceneTranslationOffset.y = in.HeadPose.Translation.y - 1.5f; // Ajusta a altura da tela para os olhos
                m_recenterFiredThisHold = true;
                FireHaptic(RightHandPath, 0.5f, 30000000 /* 30ms */);
            }
        } else {
            if (prevMenu && !m_recenterFiredThisHold) {
                bool isCurrentlyVisible = m_uiIdleTime < kUiAutoHideSeconds;
                m_uiIdleTime = isCurrentlyVisible ? kUiAutoHideSeconds : 0.0f;
            }
            m_menuHoldTime = 0.0f;
            m_recenterFiredThisHold = false;
        }
        prevMenu = currMenu;

        static int frameCount = 0;
        frameCount++;
        if (frameCount % 6 == 0) { // Update approx 10 times per sec at 60fps
            get_video_progress(&m_lastKnownProgressCurrent, &m_lastKnownProgressTotal);

            if (m_lastKnownProgressTotal > 0.0f) {
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java && java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID updateMethod = env->GetStaticMethodID(vrActivityClass, "updateMediaProgress", "(Lcom/tucavr/VRActivity;FF)V");
                    if (updateMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, updateMethod, java->ActivityObject, m_lastKnownProgressCurrent, m_lastKnownProgressTotal);
                    }
                    env->DeleteLocalRef(vrActivityClass);
                }
            }

            // Feedback de loading/play-pause (nao gated por progressTotal>0:
            // precisa disparar tambem no PRIMEIRO load, antes de qualquer
            // duracao ser conhecida — e exatamente esse o momento em que o
            // usuario mais precisa ver que algo esta acontecendo).
            {
                uint32_t isLoading = get_playback_is_loading();
                uint32_t isPlaying = get_playback_is_playing();
                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java && java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID stateMethod = env->GetStaticMethodID(vrActivityClass, "updateMediaState", "(Lcom/tucavr/VRActivity;ZZ)V");
                    if (stateMethod) {
                        env->CallStaticVoidMethod(vrActivityClass, stateMethod, java->ActivityObject,
                            (jboolean)(isLoading != 0), (jboolean)(isPlaying != 0));
                    }
                    env->DeleteLocalRef(vrActivityClass);
                }
            }

            // HUD de debug (docs/DEBUGGING.md)
            if (g_debugStatsEnabled.load(std::memory_order_relaxed)) {
                DebugStats stats;
                stats.backend = "GLES";
                stats.screenMode = ScreenModeName(m_screenMode);
                stats.stereoLayout = (int)m_flatStereoLayout;
                stats.polar180 = (int)m_uPolar180;
                stats.swapEyes = (int)m_swapEyesF;
                stats.hasActiveFrame = (m_lastBuffer != nullptr) ? 1 : 0;
                stats.msSinceLastVideoFrame = m_msSinceLastVideoFrame;
                stats.videoFps = m_videoFps;
                stats.decodedFps = m_decodedFps;
                stats.outputFps = m_outputFps;
                stats.droppedFps = m_droppedFps;
                stats.videoJitterMs = m_videoJitterMs;
                stats.netMBs = m_netMBs;
                stats.videoQueueDepth = m_videoQueueDepth;
                stats.seekLatencyMs = get_last_seek_latency_ms();
                stats.smoothedFps = m_smoothedFps;
                stats.lastFrameMs = m_lastFrameMs;
                stats.stutterCount = m_stutterCount;
                stats.freezeCount = m_freezeCount;
                stats.thermalLevel = m_thermalLevel;
                stats.renderResolutionScale = 1.0f;
                stats.displayRefreshRate = 90.0f;
                stats.avDriftMs = get_last_av_drift_ms();
                stats.netLastFetchMs = get_network_last_block_fetch_ms();
                stats.netBlocksFetched = get_network_blocks_fetched();
                stats.netBlocksDiscarded = get_network_blocks_discarded();
                stats.foveationEnabled = (int)get_foveation_enabled();
                stats.spatialAudioMode = (int)get_spatial_audio_mode();
                stats.spatialHeadTracking = (int)get_spatial_audio_head_tracking();
                stats.playbackSpeed = get_playback_speed();
                stats.audioVolume = get_video_volume();
                stats.audioTrackIndex = (int)get_audio_track_index();
                stats.audioTrackCount = (int)get_audio_track_count();
                stats.subtitleTrackIndex = get_subtitle_track();
                stats.subtitleOffsetMs = (int32_t)get_subtitle_offset_ms();

                // Mantido em paridade de tamanho com o caminho Vulkan (vr_player_input_vulkan.h)
                // apenas por segurança de buffer — GLES não recebe campos novos (backend congelado).
                char hudBuffer[4096];
                SerializeDebugStats(stats, hudBuffer, sizeof(hudBuffer));

                const xrJava* java = GetContext();
                JNIEnv* env = nullptr;
                if (java && java->Vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                    jclass vrActivityClass = env->GetObjectClass(java->ActivityObject);
                    jmethodID hudMethod = env->GetStaticMethodID(vrActivityClass, "updateDebugHud", "(Lcom/tucavr/VRActivity;Ljava/lang/String;)V");
                    if (hudMethod) {
                        jstring hudStr = env->NewStringUTF(hudBuffer);
                        env->CallStaticVoidMethod(vrActivityClass, hudMethod, java->ActivityObject, hudStr);
                        env->DeleteLocalRef(hudStr);
                    }
                    env->DeleteLocalRef(vrActivityClass);
                }
            }
        }

        // --- MOVER/REDIMENSIONAR A TELA VIRTUAL (T3.6 - Corrigido com trava de intenção) ---
        // Exige intenção explícita: só redimensiona ou move se o Grip estiver pressionado.
        // Sem grip: o thumbstick direito NUNCA move a tela acidentalmente.
        {
            const float kDeadzone = 0.15f;
            OVR::Vector2f stick = in.RightRemoteJoystick;
            if (fabsf(stick.x) < kDeadzone) stick.x = 0.0f;
            if (fabsf(stick.y) < kDeadzone) stick.y = 0.0f;

            bool gripHeld = in.RightRemoteGripTrigger > 0.5f;
            bool triggerHeld = in.RightRemoteIndexTrigger > 0.5f;

            if (gripHeld) {
                if (triggerHeld && (stick.x != 0.0f || stick.y != 0.0f)) {
                    // Modo ajuste de posição direto (Grip + Trigger)
                    const float kMoveSpeedMetersPerSec = 1.5f;
                    m_screenPosition.z -= stick.y * kMoveSpeedMetersPerSec * in.DeltaSeconds;
                    m_screenPosition.y += stick.x * kMoveSpeedMetersPerSec * in.DeltaSeconds;
                    m_screenPosition.z = std::min(-0.8f, std::max(m_screenPosition.z, -10.0f));
                    m_screenPosition.y = std::max(0.3f, std::min(m_screenPosition.y, 3.5f));
                } else if (stick.y != 0.0f) {
                    // Redimensionamento (Grip + Stick Y)
                    const float kResizeSpeedMetersPerSec = 1.2f;
                    float newWidth = m_screenScale.x + stick.y * kResizeSpeedMetersPerSec * in.DeltaSeconds;
                    newWidth = std::max(0.8f, std::min(newWidth, 8.0f));
                    m_screenScale.x = newWidth;
                    m_screenScale.y = newWidth * (9.0f / 16.0f);
                }
            }
        }

        // T4.4: thumbstick esquerdo = seek (X, com repeat/cooldown pois seek() e uma
        // operacao pesada que recria threads - ver T2.6) e volume (Y, continuo e
        // barato pois e so uma escrita atomica).
        {
            const float kDeadzone = 0.2f;
            OVR::Vector2f leftStick = in.LeftRemoteJoystick;
            if (fabsf(leftStick.x) < kDeadzone) leftStick.x = 0.0f;
            if (fabsf(leftStick.y) < kDeadzone) leftStick.y = 0.0f;

            if (leftStick.y != 0.0f) {
                float vol = get_video_volume();
                vol = std::max(0.0f, std::min(1.0f, vol + leftStick.y * 0.5f * in.DeltaSeconds));
                set_video_volume(vol);
            }

            m_seekRepeatCooldown = std::max(0.0f, m_seekRepeatCooldown - in.DeltaSeconds);
            if (leftStick.x != 0.0f && m_seekRepeatCooldown <= 0.0f && m_lastKnownProgressTotal > 0.0f) {
                const float kSeekJumpSeconds = 10.0f;
                float target = m_lastKnownProgressCurrent + (leftStick.x > 0.0f ? kSeekJumpSeconds : -kSeekJumpSeconds);
                target = std::max(0.0f, std::min(target, m_lastKnownProgressTotal));
                seek_video_playback(target);
                m_seekRepeatCooldown = 0.5f;
            }
        }

        AHardwareBuffer* buffer = get_current_video_frame();
        
        static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC eglGetNativeClientBufferANDROID = 
            (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
        static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = 
            (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = 
            (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = 
            (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");

        if (g_newVideoSessionRequested.exchange(false)) {
            m_isVideoActive = true;
        }

        if (g_stopVideoRequested.exchange(false)) {
            LOGI("VRPlayerApp: parada solicitada — limpando buffers e encerrando renderizacao do video");
            m_isVideoActive = false;
            m_lastBuffer = nullptr;
            m_msSinceLastVideoFrame = 0.0f;
            m_videoStallLogged = false;
            m_videoGapHistoryCount = 0;
            m_videoFps = 0.0f;
            m_videoJitterMs = 0.0f;
            m_controlsAlpha = 0.0f;
            m_controlsIdleTime = kUiAutoHideSeconds;
            g_requestUiPanelVisible.store(true);
        }

        if (buffer == nullptr && m_lastBuffer != nullptr) {
            LOGI("VRPlayerApp: video parou de produzir frames (get_current_video_frame() -> null) — mantendo ultimo frame na tela ate a proxima sessao (load/seek) produzir um novo");
            AHardwareBuffer* frozenBuffer = m_lastBuffer;
            m_lastBuffer = nullptr;
            m_msSinceLastVideoFrame = 0.0f;
            m_videoStallLogged = false;
            m_videoGapHistoryCount = 0; // nao misturar cadencia do video anterior com o proximo
            m_videoFps = 0.0f;
            m_videoJitterMs = 0.0f;
            // NAO deleta m_textureId/m_eglImage aqui: o quad continua
            // mostrando o ultimo frame decodificado (congelado) em vez de
            // piscar pro vazio enquanto stop()+load_at() roda em background
            // (T-seek-ux, docs no chat — pode levar segundos em rede,
            // especialmente SFTP). Seguro porque eglCreateImageKHR com
            // EGL_NATIVE_BUFFER_ANDROID ja mantem sua propria referencia no
            // AHardwareBuffer nativo, independente do AImageReader que o
            // produziu ser destruido do lado Rust (mesma garantia de
            // plataforma que ja sustenta m_eglImageCache dentro de uma
            // sessao) — mas nunca validado atravessando uma troca de
            // ImageReader entre sessoes, exige confirmacao em hardware real.
            // So limpa o CACHE de lookup por ponteiro: ele existe pra
            // reaproveitar EGLImage quando o MESMO AHardwareBuffer* volta a
            // aparecer dentro da mesma sessao; entre sessoes o ImageReader
            // antigo morre e um ponteiro novo pode colidir por acaso com um
            // ja cacheado, entao mante-lo arriscaria reusar o EGLImage
            // errado. A entrada do buffer congelado (frozenBuffer, ainda em
            // tela via m_eglImage) fica de fora de proposito.
            if (eglDestroyImageKHR) {
                for (auto it = m_eglImageCache.begin(); it != m_eglImageCache.end(); ) {
                    if (it->first == frozenBuffer) { ++it; continue; }
                    eglDestroyImageKHR(eglGetCurrentDisplay(), it->second);
                    it = m_eglImageCache.erase(it);
                }
            }
        } else if (buffer && buffer != m_lastBuffer) {
            m_isVideoActive = true;
            // So loga a transicao null->frame (video comecou a produzir
            // frames), nao toda troca de buffer entre frames decodificados
            // (isso acontece a cada frame de video durante playback normal
            // e encheria o logcat de spam sem informacao nova).
            if (m_lastBuffer == nullptr) {
                LOGI("VRPlayerApp: video comecou a produzir frames (1o AHardwareBuffer recebido)");
            } else {
                // So conta como amostra de cadencia se ja havia um frame
                // antes (nao a latencia de startup do 1o frame, categoria
                // diferente).
                PushVideoGapSample(m_msSinceLastVideoFrame);
            }
            m_lastBuffer = buffer;
            m_msSinceLastVideoFrame = 0.0f;
            m_videoStallLogged = false;

            auto cached = m_eglImageCache.find(buffer);
            if (cached != m_eglImageCache.end()) {
                m_eglImage = cached->second;
            } else {
                EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(buffer);
                EGLint attribs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
                m_eglImage = EGL_NO_IMAGE_KHR;
                if (eglCreateImageKHR) {
                    m_eglImage = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, attribs);
                    if (m_eglImage == EGL_NO_IMAGE_KHR) {
                        LOGI("VRPlayerApp: eglCreateImageKHR FAILED! Error: 0x%x", eglGetError());
                    }
                }
                if (m_eglImage != EGL_NO_IMAGE_KHR) {
                    if (m_eglImageCache.size() >= 6 && eglDestroyImageKHR) {
                        auto oldest = m_eglImageCache.begin();
                        eglDestroyImageKHR(eglGetCurrentDisplay(), oldest->second);
                        m_eglImageCache.erase(oldest);
                    }
                    m_eglImageCache[buffer] = m_eglImage;
                }
            }

            if (m_eglImage != EGL_NO_IMAGE_KHR && glEGLImageTargetTexture2DOES) {
                if (m_textureId == 0) {
                    glGenTextures(1, &m_textureId);
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_textureId);
                    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    
                    // CRITICAL: Update surface definition!
                    m_surfaceDef.graphicsCommand.Textures[0].texture = m_textureId;
                } else {
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_textureId);
                }
                glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)m_eglImage);
                GLenum err = glGetError();
                if (err != GL_NO_ERROR) {
                    LOGI("VRPlayerApp: glEGLImageTargetTexture2DOES failed! GL error: 0x%x", err);
                }
                glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
            }
        }
    }

    // Qualquer mudanca na sequencia do bridge conta como evento novo — nao ha
    // relogio compartilhado com o Rust.
    void UpdateFeedbackOverlay(float deltaSeconds, float fadeStep) {
        uint64_t event = get_playback_feedback_event();
        uint32_t seq = static_cast<uint32_t>(event >> 32);
        if (seq != m_feedbackSeq) {
            m_feedbackSeq = seq;
            m_feedbackKind = static_cast<vrplayer::FeedbackKind>(event & 0xFFFFFFFFu);
            m_feedbackHoldTime = 0.0f;
        } else {
            m_feedbackHoldTime += deltaSeconds;
        }
        // Pause fica parado na tela (nao desaparece sozinho) — so some quando um
        // novo evento troca m_feedbackKind (ex: play). Play/seek continuam com
        // hold+fade normal, sao acoes pontuais, nao um estado persistente.
        float feedbackTargetAlpha = 0.0f;
        if (m_feedbackKind == vrplayer::FeedbackKind::Pause) {
            feedbackTargetAlpha = 1.0f;
        } else if (m_feedbackKind != vrplayer::FeedbackKind::None &&
                   m_feedbackHoldTime < vrplayer::kFeedbackHoldSeconds) {
            feedbackTargetAlpha = 1.0f;
        }
        m_feedbackAlpha = MoveTowards(m_feedbackAlpha, feedbackTargetAlpha, fadeStep);
    }

    virtual void Render(const OVRFW::ovrApplFrameIn& in, OVRFW::ovrRendererOutput& out) override {
        // --- PROCESS SCRUB OVERLAY TEXTURE UPDATE ---
        // So a thread dona do contexto GL (esta) pode chamar glTexImage2D —
        // ver g_scrubOverlay* e nativeUpdateScrubOverlay acima.
        if (g_scrubOverlayDirty.exchange(false)) {
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            {
                std::lock_guard<std::mutex> lock(g_scrubOverlayMutex);
                rgba = g_scrubOverlayRgba;
                w = g_scrubOverlayWidth;
                h = g_scrubOverlayHeight;
            }
            if (!rgba.empty() && w > 0 && h > 0 && rgba.size() >= static_cast<size_t>(w) * h * 4) {
                if (m_scrubOverlayTextureId == 0) {
                    glGenTextures(1, &m_scrubOverlayTextureId);
                    glBindTexture(GL_TEXTURE_2D, m_scrubOverlayTextureId);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                } else {
                    glBindTexture(GL_TEXTURE_2D, m_scrubOverlayTextureId);
                }
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                glBindTexture(GL_TEXTURE_2D, 0);
                static bool loggedUpload = false;
                if (!loggedUpload) {
                    loggedUpload = true;
                    LOGI("scrub overlay: textura criada/atualizada %ux%u, id=%u", w, h, m_scrubOverlayTextureId);
                }
            } else {
                static bool loggedRejected = false;
                if (!loggedRejected) {
                    loggedRejected = true;
                    LOGI("scrub overlay: upload rejeitado, w=%u h=%u rgba.size=%zu", w, h, rgba.size());
                }
            }
        }

        // --- PROCESS UI TEXTURE UPDATE ---
        if (m_uiImageReader) {
            AImage* image = nullptr;
            if (AImageReader_acquireLatestImage(m_uiImageReader, &image) == AMEDIA_OK && image) {
                AHardwareBuffer* buffer = nullptr;
                AImage_getHardwareBuffer(image, &buffer);
                if (buffer) {
                    static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC eglGetNativeClientBufferANDROID = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
                    if (m_uiEglImage != EGL_NO_IMAGE_KHR) {
                        static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
                        if (eglDestroyImageKHR) eglDestroyImageKHR(eglGetCurrentDisplay(), m_uiEglImage);
                        m_uiEglImage = EGL_NO_IMAGE_KHR;
                    }
                    EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(buffer);
                    EGLint eglImageAttributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
                    static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
                    if (eglCreateImageKHR) {
                        m_uiEglImage = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, eglImageAttributes);
                        if (m_uiEglImage != EGL_NO_IMAGE_KHR) {
                            if (m_uiTextureId == 0) {
                                glGenTextures(1, &m_uiTextureId);
                                glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_uiTextureId);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                            }
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_uiTextureId);
                            static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
                            if (glEGLImageTargetTexture2DOES) glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, m_uiEglImage);
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
                        }
                    }
                }
                AImage_delete(image);
            }
        }
        
        // --- PROCESS CONTROLS UI TEXTURE UPDATE ---
        if (m_controlsImageReader) {
            AImage* image = nullptr;
            if (AImageReader_acquireLatestImage(m_controlsImageReader, &image) == AMEDIA_OK && image) {
                AHardwareBuffer* buffer = nullptr;
                AImage_getHardwareBuffer(image, &buffer);
                if (buffer) {
                    static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC eglGetNativeClientBufferANDROID = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
                    if (m_controlsEglImage != EGL_NO_IMAGE_KHR) {
                        static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
                        if (eglDestroyImageKHR) eglDestroyImageKHR(eglGetCurrentDisplay(), m_controlsEglImage);
                        m_controlsEglImage = EGL_NO_IMAGE_KHR;
                    }
                    EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(buffer);
                    EGLint eglImageAttributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
                    static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
                    if (eglCreateImageKHR) {
                        m_controlsEglImage = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, eglImageAttributes);
                        if (m_controlsEglImage != EGL_NO_IMAGE_KHR) {
                            if (m_controlsTextureId == 0) {
                                glGenTextures(1, &m_controlsTextureId);
                                glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_controlsTextureId);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                            }
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_controlsTextureId);
                            static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
                            if (glEGLImageTargetTexture2DOES) glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, m_controlsEglImage);
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
                        }
                    }
                }
                AImage_delete(image);
            }
        }

        // --- PROCESS MODAL UI TEXTURE UPDATE (3o Quad) ---
        if (m_modalImageReader) {
            AImage* image = nullptr;
            if (AImageReader_acquireLatestImage(m_modalImageReader, &image) == AMEDIA_OK && image) {
                AHardwareBuffer* buffer = nullptr;
                AImage_getHardwareBuffer(image, &buffer);
                if (buffer) {
                    static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC eglGetNativeClientBufferANDROID = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
                    if (m_modalEglImage != EGL_NO_IMAGE_KHR) {
                        static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
                        if (eglDestroyImageKHR) eglDestroyImageKHR(eglGetCurrentDisplay(), m_modalEglImage);
                        m_modalEglImage = EGL_NO_IMAGE_KHR;
                    }
                    EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(buffer);
                    EGLint eglImageAttributes[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
                    static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
                    if (eglCreateImageKHR) {
                        m_modalEglImage = eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, eglImageAttributes);
                        if (m_modalEglImage != EGL_NO_IMAGE_KHR) {
                            if (m_modalTextureId == 0) {
                                glGenTextures(1, &m_modalTextureId);
                                glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_modalTextureId);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                                glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                            }
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_modalTextureId);
                            static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
                            if (glEGLImageTargetTexture2DOES) glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, m_modalEglImage);
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
                        }
                    }
                }
                AImage_delete(image);
            }
        }

        // T2.7: "o conteudo 360 E o ambiente" — a esfera e a tela plana sao
        // mutuamente exclusivas, nunca as duas ao mesmo tempo. Entre os 3
        // programas (mono, estereo-flat, esfera-mono-ou-estereo) so um e
        // desenhado por frame, escolhido pelo ScreenMode atual.
        bool sphereActive = IsSphereMode(m_screenMode);
        bool flatStereoActive = IsFlatStereoMode(m_screenMode);
        if (g_scrubOverlayVisible.load()) {
            static int scrubDebugFrameCount = 0;
            if ((scrubDebugFrameCount++ % 30) == 0) {
                LOGI("scrub overlay debug: mode=%d sphereActive=%d textureId=%u screenScale=(%.2f,%.2f)",
                     (int)m_screenMode, (int)sphereActive, m_scrubOverlayTextureId, m_screenScale.x, m_screenScale.y);
            }
        }
        if (m_isVideoActive) {
            if (sphereActive) {
                // T2.4/T2.5: m_sphereProgram agora sabe recortar por olho
                // (uStereoLayout/uSwapEyes, setados em UpdateScreenModeUniforms)
                // — ver o fragment shader em SessionInit() pra convencao exata
                // de empacotamento (SBS/OU) e a ressalva honesta sobre Vr180SBS
                // nunca ter sido validado contra um arquivo real.
                m_sphereSurfaceDef.graphicsCommand.Textures[0].texture = m_textureId;
                m_sphereSurfaceDef.graphicsCommand.BindUniformTextures();
                out.Surfaces.push_back(OVRFW::ovrDrawSurface(m_sphereTransform, &m_sphereSurfaceDef));
            } else if (flatStereoActive) {
                // T1.1/T1.2/T1.5: separacao real de olho pro quad SBS/OU (half e
                // full usam a MESMA matematica de UV — a diferenca entre half/full
                // e so a densidade de pixels por olho na fonte, nao afeta o corte
                // — ver T1.3 no doc). Mesma posicao/escala ajustavel do quad mono.
                m_stereoFlatSurfaceDef.graphicsCommand.Textures[0].texture = m_textureId;
                m_stereoFlatSurfaceDef.graphicsCommand.BindUniformTextures();
                OVR::Vector3f worldScreenPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(m_screenPosition);
                OVR::Matrix4f transform = OVR::Matrix4f::Translation(worldScreenPos) * OVR::Matrix4f::RotationY(m_sceneYawOffset) *
                    OVR::Matrix4f::Scaling(m_screenScale.x, m_screenScale.y, 1.0f);
                out.Surfaces.push_back(OVRFW::ovrDrawSurface(transform, &m_stereoFlatSurfaceDef));
                if (m_scrubOverlayTextureId != 0 && g_scrubOverlayVisible.load()) {
                    m_scrubOverlaySurfaceDef.graphicsCommand.Textures[0].texture = m_scrubOverlayTextureId;
                    m_scrubOverlaySurfaceDef.graphicsCommand.BindUniformTextures();
                    out.Surfaces.push_back(OVRFW::ovrDrawSurface(transform, &m_scrubOverlaySurfaceDef));
                }
            } else {
                // Flat2D: quad mono normal, posicao/escala ajustaveis pelo
                // usuario via thumbstick (T3.6).
                OVR::Vector3f worldScreenPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(m_screenPosition);
                OVR::Matrix4f transform = OVR::Matrix4f::Translation(worldScreenPos) * OVR::Matrix4f::RotationY(m_sceneYawOffset) *
                    OVR::Matrix4f::Scaling(m_screenScale.x, m_screenScale.y, 1.0f);
                out.Surfaces.push_back(OVRFW::ovrDrawSurface(transform, &m_surfaceDef));
                // Preview de arrasto (T-seek-ux): mesmo transform do quad de
                // video, so no modo plano (sphereActive ja exclui 360/180 acima).
                if (m_scrubOverlayTextureId != 0 && g_scrubOverlayVisible.load()) {
                    m_scrubOverlaySurfaceDef.graphicsCommand.Textures[0].texture = m_scrubOverlayTextureId;
                    m_scrubOverlaySurfaceDef.graphicsCommand.BindUniformTextures();
                    out.Surfaces.push_back(OVRFW::ovrDrawSurface(transform, &m_scrubOverlaySurfaceDef));
                }
            }
        }

        // Painel do File Browser: billboard + fade in/out por auto-hide (T4.3/T4.5).
        // m_uiTransform/m_uiAlpha sao calculados em Update() para casar exatamente
        // com o raycast (evita transforms duplicados e divergentes entre os dois).
        if (m_uiTextureId != 0 && m_uiAlpha > 0.01f) {
            m_uiSurfaceDef.graphicsCommand.Textures[0].texture = m_uiTextureId;
            m_uiSurfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_EXTERNAL_OES;
            m_uiSurfaceDef.graphicsCommand.BindUniformTextures();
            out.Surfaces.push_back(OVRFW::ovrDrawSurface(m_uiTransform, &m_uiSurfaceDef));
        }

        // Painel de controles embaixo do video, com o mesmo fade por auto-hide.
        if (m_controlsTextureId != 0 && m_controlsAlpha > 0.01f) {
            m_controlsSurfaceDef.graphicsCommand.Textures[0].texture = m_controlsTextureId;
            m_controlsSurfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_EXTERNAL_OES;
            m_controlsSurfaceDef.graphicsCommand.BindUniformTextures();
            out.Surfaces.push_back(OVRFW::ovrDrawSurface(m_controlsTransform, &m_controlsSurfaceDef));
        }

        // Painel Modal frontal flutuante (3o Quad)
        if (m_modalTextureId != 0 && m_modalAlpha > 0.01f) {
            m_modalSurfaceDef.graphicsCommand.Textures[0].texture = m_modalTextureId;
            m_modalSurfaceDef.graphicsCommand.Textures[0].target = GL_TEXTURE_EXTERNAL_OES;
            m_modalSurfaceDef.graphicsCommand.BindUniformTextures();
            out.Surfaces.push_back(OVRFW::ovrDrawSurface(m_modalTransform, &m_modalSurfaceDef));
        }

        // Posicao/orientacao da tela, mas sem a escala dela: o icone tem
        // tamanho fixo, nao acompanha o redimensionamento da tela.
        if (m_feedbackAlpha > 0.01f && m_feedbackKind != vrplayer::FeedbackKind::None) {
            OVR::Vector3f worldScreenPos = m_sceneTranslationOffset + OVR::Matrix4f::RotationY(m_sceneYawOffset).Transform(m_screenPosition);
            OVR::Matrix4f feedbackTransform = OVR::Matrix4f::Translation(worldScreenPos) *
                OVR::Matrix4f::RotationY(m_sceneYawOffset) *
                OVR::Matrix4f::Translation(OVR::Vector3f(0.0f, 0.0f, vrplayer::kFeedbackDepthOffset)) *
                OVR::Matrix4f::Scaling(vrplayer::kFeedbackScale, vrplayer::kFeedbackScale, 1.0f);
            m_feedbackSurfaceDef.geo = m_feedbackGeo[static_cast<uint32_t>(m_feedbackKind)];
            out.Surfaces.push_back(OVRFW::ovrDrawSurface(feedbackTransform, &m_feedbackSurfaceDef));
        }

        m_beamRenderer.Frame(in, out.FrameMatrices.CenterView);
        m_beamRenderer.Render(out.Surfaces);
    }

    virtual void SessionEnd() override {
        m_surfaceRender.Shutdown();
        m_beamRenderer.Shutdown();
        if (m_textureId != 0) {
            glDeleteTextures(1, &m_textureId);
            m_textureId = 0;
        }

        // Stop audio and video threads when session ends
        stop_video_playback();

        if (m_eglImage != EGL_NO_IMAGE_KHR) {
            static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = 
                (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
            if (eglDestroyImageKHR) eglDestroyImageKHR(eglGetCurrentDisplay(), m_eglImage);
            m_eglImage = EGL_NO_IMAGE_KHR;
        }
        m_surfaceDef.geo.Free();
        OVRFW::GlProgram::Free(m_program);
        m_stereoFlatSurfaceDef.geo.Free();
        OVRFW::GlProgram::Free(m_stereoFlatProgram);
        m_sphereSurfaceDef.geo.Free();
        OVRFW::GlProgram::Free(m_sphereProgram);
        m_scrubOverlaySurfaceDef.geo.Free();
        OVRFW::GlProgram::Free(m_scrubOverlayProgram);
        if (m_scrubOverlayTextureId != 0) {
            glDeleteTextures(1, &m_scrubOverlayTextureId);
            m_scrubOverlayTextureId = 0;
        }
        // m_feedbackSurfaceDef.geo e so uma COPIA de um destes handles —
        // liberar os dois seria double free das mesmas VBO/VAO.
        for (uint32_t kind = 1; kind < vrplayer::kFeedbackKindCount; kind++) {
            m_feedbackGeo[kind].Free();
        }
        OVRFW::GlProgram::Free(m_feedbackProgram);
    }

private:
    static constexpr float kUiAutoHideSeconds = 5.0f;
    static constexpr float kUiFadeDuration = 0.35f;

    // Overlay de feedback: uma geometria por FeedbackKind, um surfaceDef so.
    OVRFW::GlProgram m_feedbackProgram;
    OVRFW::ovrSurfaceDef m_feedbackSurfaceDef;
    OVRFW::GlGeometry m_feedbackGeo[vrplayer::kFeedbackKindCount];
    vrplayer::FeedbackKind m_feedbackKind = vrplayer::FeedbackKind::None;
    uint32_t m_feedbackSeq = 0;
    float m_feedbackHoldTime = 0.0f;
    float m_feedbackAlpha = 0.0f;

    // Posicao/tamanho da tela virtual, ajustaveis em runtime (T3.6 - Padrão Cinematográfico)
    OVR::Vector3f m_screenPosition = OVR::Vector3f(0.0f, 1.5f, -2.4f);
    OVR::Vector2f m_screenScale = OVR::Vector2f(2.8f, 1.575f);

    // T1.1/T1.2/T1.5: quad SBS/OU com separacao real de olho — programa e
    // geometria proprios, separados de m_program (que continua servindo o
    // quad 2D mono E os paineis de UI/controles, que nunca podem ser
    // recortados por olho).
    OVRFW::GlProgram m_stereoFlatProgram;
    OVRFW::ovrSurfaceDef m_stereoFlatSurfaceDef;
    float m_flatStereoLayout = 0.0f; // uniform: 1=SBS, 2=OU (ver stereoFlatFragmentShader)

    // T2: esfera 360/180, mono OU estereo (T2.4/T2.5) — o mesmo programa/
    // geometria serve os dois casos, diferenciados pelos uniforms
    // uPolar180/uStereoLayout (ver UpdateScreenModeUniforms). Raio de 20m:
    // bem alem de qualquer painel de UI (que ficam a ~1.5-2.2m), dentro da
    // faixa near/far padrao do OVRFW.
    static constexpr float kSphereRadius = 20.0f;
    // T4.3: long-press no botao Menu = recenter. 0.6s e o limiar padrao de
    // "long press" do Android (ViewConfiguration.getLongPressTimeout()),
    // reaproveitado aqui por familiaridade — nunca validado em headset real
    // quanto a "sensacao" do timing (ver nota de N/A validation no doc).
    static constexpr float kRecenterHoldSeconds = 0.6f;
    OVRFW::GlProgram m_sphereProgram;
    OVRFW::ovrSurfaceDef m_sphereSurfaceDef;
    ScreenMode m_screenMode = ScreenMode::Flat2D;
    float m_uPolar180 = 0.0f; // uniform: 0=360 completo, 1=180 (ver fragment shader da esfera)
    float m_sphereStereoLayout = 0.0f; // uniform: 0=mono, 1=SBS, 2=OU (ver fragment shader da esfera)
    float m_swapEyesF = 0.0f; // T1.5: espelha get_swap_eyes(), compartilhado pelos 2 programas estereo
    float m_sharpness = 0.5f; // uniform CAS: 0=mais leve (peak -8), 1=mais forte (peak -5). So usado se kSharpenEnabled.
    float m_sceneYawOffset = 0.0f; // T4.3: recenter — offset de yaw aplicado a cena
    float m_videoSphereYawOffset = 0.0f; // Rotacao inicial da esfera extraida de metadados do container
    PFN_xrRequestDisplayRefreshRateFB m_pfnRequestDisplayRefreshRateFB = nullptr;
    uint32_t m_thermalLevel = 0;
    OVR::Vector3f m_sceneTranslationOffset = OVR::Vector3f(0.0f, 0.0f, 0.0f);
    OVR::Matrix4f m_sphereTransform;

    // Metricas de performance (debug, ver docs/DEBUGGING.md) — FPS suavizado
    // (media movel exponencial de 1/DeltaSeconds) e contadores de
    // stutter/freeze. `in.DeltaSeconds` ja vem do OVRFW por frame, entao nao
    // precisa medir wall-clock na mao (diferente do caminho Vulkan, que nao
    // tem esse equivalente pronto).
    static constexpr float kStutterThresholdMs = 20.0f;  // ~1 vsync perdido a 90Hz
    static constexpr float kFreezeThresholdMs = 250.0f;  // stall claro, nao so reprojection
    float m_smoothedFps = 0.0f;
    float m_lastFrameMs = 0.0f;
    int m_stutterCount = 0;
    int m_freezeCount = 0;

    // Metrica SEPARADA de fps/stutter/freeze acima: aquelas medem o LOOP DE
    // RENDER (a cena XR sendo desenhada), nao o video em si — o loop pode
    // rodar liso a 90fps redesenhando o MESMO frame de video repetido, se o
    // decode travar (rede lenta, MediaCodec atrasado). Rastreado aqui: tempo
    // desde a ULTIMA vez que o AHardwareBuffer de video mudou de fato (ver
    // bloco de troca de buffer mais abaixo, onde isso zera). Se esse numero
    // ficar alto com o video "ativo" (nao pausado pelo usuario), o problema
    // e no pipeline de decode/rede, nao na renderizacao.
    static constexpr float kVideoStallThresholdMs = 500.0f;
    float m_msSinceLastVideoFrame = 0.0f;
    bool m_videoStallLogged = false;

    // Judder de video: vidGap (acima) so mostra o gap ATUAL, amostrado no
    // HUD a ~10Hz — um video pode nunca passar de, digamos, 200ms e ainda
    // assim ter cadencia irregular (20/20/90/20/90ms...), que E percebido
    // como falta de fluidez mesmo sem nenhuma amostra isolada ser alarmante.
    // Mantem um historico circular dos ultimos N gaps (cada "gap" = quanto
    // tempo o frame anterior ficou parado na tela antes do proximo chegar)
    // pra computar taxa de entrega real (m_videoFps, difere de FPS de
    // renderizacao) e amplitude de variacao (m_videoJitterMs, max-min da
    // janela) — mais o log de PushVideoGapSample, que compara cada gap novo
    // contra a media RECENTE (nao um limiar fixo) porque um video de 24fps
    // tem gaps ~41ms normalmente (nao e judder), enquanto o mesmo valor
    // seria uma anomalia clara num video de 60fps.
    static constexpr int kVideoGapHistorySize = 30;
    float m_videoGapHistory[kVideoGapHistorySize] = {};
    int m_videoGapHistoryCount = 0;
    int m_videoGapHistoryIndex = 0;
    float m_videoFps = 0.0f;
    float m_videoJitterMs = 0.0f;

    // Decode real (ground truth do lado Rust, ver TextureOutput::frames_decoded)
    // vs. m_videoFps acima (o que o C++ CONSEGUE OBSERVAR via polling). Se os
    // dois divergirem, o gargalo esta no consumo (import/cache Vulkan, taxa
    // de polling), nao no decode em si. Amostrado a ~1Hz (nao a cada frame —
    // contagem de decode e uma taxa baixa, nao precisa de mais resolucao).
    static constexpr float kDecodedFpsPollIntervalMs = 1000.0f;
    float m_decodedFpsPollAccumMs = 0.0f;
    uint64_t m_lastDecodedFrameCount = 0;
    float m_decodedFps = 0.0f;

    // Instrumentacao adicional desta sessao (docs/NETWORK-IO-PERFORMANCE.md),
    // amostrada na MESMA janela de 1Hz que m_decodedFps acima — ver
    // comentario equivalente em AppState::outputFps (vr_player_app_vulkan.cpp).
    uint64_t m_lastOutputFrameCount = 0;
    float m_outputFps = 0.0f;
    uint64_t m_lastDroppedFrameCount = 0;
    float m_droppedFps = 0.0f;
    uint64_t m_lastNetworkBytes = 0;
    float m_netMBs = 0.0f;
    uint32_t m_videoQueueDepth = 0;

    void PushVideoGapSample(float gapMs) {
        if (gapMs <= 0.0f) return;

        if (m_videoGapHistoryCount >= 5) {
            float prevAvg = 0.0f;
            for (int i = 0; i < m_videoGapHistoryCount; i++) prevAvg += m_videoGapHistory[i];
            prevAvg /= m_videoGapHistoryCount;
            if (gapMs > prevAvg * 2.0f && gapMs > prevAvg + 20.0f) {
                LOGW("VRPlayerApp: video judder — frame ficou %.0fms na tela (media recente %.0fms)",
                    gapMs, prevAvg);
            }
        }

        m_videoGapHistory[m_videoGapHistoryIndex] = gapMs;
        m_videoGapHistoryIndex = (m_videoGapHistoryIndex + 1) % kVideoGapHistorySize;
        if (m_videoGapHistoryCount < kVideoGapHistorySize) m_videoGapHistoryCount++;

        float sum = 0.0f, minV = 1e9f, maxV = 0.0f;
        for (int i = 0; i < m_videoGapHistoryCount; i++) {
            float v = m_videoGapHistory[i];
            sum += v;
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
        }
        float avg = sum / m_videoGapHistoryCount;
        m_videoFps = (avg > 0.0f) ? (1000.0f / avg) : 0.0f;
        m_videoJitterMs = maxV - minV;
    }

    float m_menuHoldTime = 0.0f;
    bool m_recenterFiredThisHold = false;
    bool m_needsOsRecenter = false;

    // Auto-hide + billboard + alpha blending dos paineis de UI (T4.3/T4.5)
    float m_videoAlpha = 1.0f;
    float m_uiAlpha = 1.0f;
    float m_controlsAlpha = 1.0f;
    float m_uiIdleTime = 0.0f;
    float m_controlsIdleTime = 0.0f;
    OVR::Matrix4f m_uiTransform;
    OVR::Matrix4f m_controlsTransform;

    // Raycast: smoothing de direcao + haptics de hover/click (T4.1)
    OVR::Vector3f m_smoothedRayDir = OVR::Vector3f(0.0f, 0.0f, -1.0f);
    bool m_rayDirInitialized = false;
    int m_lastHoverPanel = 0;
    XrAction m_hapticAction = XR_NULL_HANDLE;

    // Thumbstick esquerdo: seek/volume (T4.4)
    float m_seekRepeatCooldown = 0.0f;
    float m_lastKnownProgressCurrent = 0.0f;
    float m_lastKnownProgressTotal = 0.0f;

    GLuint m_textureId;
    EGLImageKHR m_eglImage;
    AHardwareBuffer* m_lastBuffer;
    bool m_isVideoActive;
    std::unordered_map<AHardwareBuffer*, EGLImageKHR> m_eglImageCache;
    OVRFW::GlProgram m_program;
    OVRFW::ovrSurfaceDef m_surfaceDef;
    OVRFW::ovrSurfaceRender m_surfaceRender;

    // Preview de arrasto sobre o quad do video (ver g_scrubOverlay* acima) —
    // textura 2D comum (nao EGLImage/EXTERNAL_OES: os bytes vem crus do
    // Kotlin via JNI, nao de um AHardwareBuffer/Surface).
    GLuint m_scrubOverlayTextureId = 0;
    OVRFW::GlProgram m_scrubOverlayProgram;
    OVRFW::ovrSurfaceDef m_scrubOverlaySurfaceDef;

    // UI System
    AImageReader* m_uiImageReader;
    GLuint m_uiTextureId;
    EGLImageKHR m_uiEglImage;
    OVRFW::ovrSurfaceDef m_uiSurfaceDef;
    
    // Controls UI System
    AImageReader* m_controlsImageReader;
    GLuint m_controlsTextureId;
    EGLImageKHR m_controlsEglImage;
    OVRFW::ovrSurfaceDef m_controlsSurfaceDef;

    // Modal UI System (3o Quad frontal flutuante)
    AImageReader* m_modalImageReader;
    GLuint m_modalTextureId;
    EGLImageKHR m_modalEglImage;
    OVRFW::ovrSurfaceDef m_modalSurfaceDef;
    OVR::Matrix4f m_modalTransform;
    float m_modalAlpha;
    bool m_modalActive;

    OVRFW::ovrBeamRenderer m_beamRenderer;
    OVRFW::ovrBeamRenderer::handle_t m_beamHandle{OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE};
    OVRFW::ovrBeamRenderer::handle_t m_cursorDotHandle{OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE};
    OVRFW::ovrBeamRenderer::handle_t m_cursorDotHandle2{OVRFW::ovrBeamRenderer::INVALID_BEAM_HANDLE};
};

ENTRY_POINT(VRPlayerApp)
